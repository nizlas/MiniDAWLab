#include "app/WindowPlacementGroupsCoordinator.h"

#include "ui/UiLayoutSettingsStore.h"

namespace
{
    /// A part the capture could not read (a minimised window, no mixer yet) keeps the stored part,
    /// so an explicit Save never drops a window from the group.
    [[nodiscard]] WindowPlacementGroupSet::Group withMissingPartsFrom(WindowPlacementGroupSet::Group captured,
                                                                     const WindowPlacementGroupSet::Group& stored)
    {
        if (!captured.hasMainWindow && stored.hasMainWindow)
        {
            captured.hasMainWindow = true;
            captured.mainWindow = stored.mainWindow;
        }
        if (!captured.hasMixer && stored.hasMixer)
        {
            captured.hasMixer = true;
            captured.mixerOpen = stored.mixerOpen;
            captured.mixerHasBounds = stored.mixerHasBounds;
            captured.mixerX = stored.mixerX;
            captured.mixerY = stored.mixerY;
            captured.mixerWidth = stored.mixerWidth;
            captured.mixerHeight = stored.mixerHeight;
        }
        if (!captured.hasMidiEditorWindow && stored.hasMidiEditorWindow)
        {
            captured.hasMidiEditorWindow = true;
            captured.midiEditorWindow = stored.midiEditorWindow;
        }
        if (!captured.hasMidiEditorWorkspace && stored.hasMidiEditorWorkspace)
        {
            captured.hasMidiEditorWorkspace = true;
            captured.midiEditorWorkspace = stored.midiEditorWorkspace;
        }
        return captured;
    }
} // namespace

WindowPlacementGroupSet::Group windowPlacementGroupFromLegacyFields(const ProjectFileV1& p)
{
    WindowPlacementGroupSet::Group g;
    g.number = 1;
    g.hasMainWindow = p.hasMainWindowBounds;
    g.mainWindow = p.mainWindowBounds;
    g.hasMixer = p.hasMixerWindow;
    g.mixerOpen = p.mixerWindow.open;
    g.mixerHasBounds = p.mixerWindow.hasBounds;
    g.mixerX = p.mixerWindow.x;
    g.mixerY = p.mixerWindow.y;
    g.mixerWidth = p.mixerWindow.width;
    g.mixerHeight = p.mixerWindow.height;
    g.hasMidiEditorWindow = p.hasMidiEditorWindowBounds;
    g.midiEditorWindow = p.midiEditorWindowBounds;
    // A legacy file without a workspace had the editor closed at save.
    g.hasMidiEditorWorkspace = true;
    g.midiEditorWorkspace = p.hasMidiEditorWorkspace ? p.midiEditorWorkspace : ProjectFileMidiEditorWorkspaceV1{};
    return g;
}

void applyWindowPlacementGroupToLegacyFields(const WindowPlacementGroupSet::Group& g, ProjectFileV1& p)
{
    if (g.hasMainWindow)
    {
        const bool follow = p.hasMainWindowBounds ? p.mainWindowBounds.followPlayhead : g.mainWindow.followPlayhead;
        p.hasMainWindowBounds = true;
        p.mainWindowBounds = g.mainWindow;
        p.mainWindowBounds.followPlayhead = follow;
    }
    if (g.hasMixer)
    {
        p.hasMixerWindow = true;
        p.mixerWindow.open = g.mixerOpen;
        p.mixerWindow.hasBounds = g.mixerHasBounds;
        p.mixerWindow.x = g.mixerX;
        p.mixerWindow.y = g.mixerY;
        p.mixerWindow.width = g.mixerWidth;
        p.mixerWindow.height = g.mixerHeight;
    }
    if (g.hasMidiEditorWindow)
    {
        p.hasMidiEditorWindowBounds = true;
        p.midiEditorWindowBounds = g.midiEditorWindow;
    }
    if (g.hasMidiEditorWorkspace)
    {
        p.hasMidiEditorWorkspace = g.midiEditorWorkspace.open;
        p.midiEditorWorkspace = g.midiEditorWorkspace;
    }
}

WindowPlacementGroupsCoordinator::WindowPlacementGroupsCoordinator(UiLayoutSettingsStore& localSettings, Callbacks callbacks)
    : localSettings_(localSettings)
    , callbacks_(std::move(callbacks))
{
}

void WindowPlacementGroupsCoordinator::notifyChanged()
{
    if (callbacks_.onGroupsChanged != nullptr)
    {
        callbacks_.onGroupsChanged();
    }
}

void WindowPlacementGroupsCoordinator::resetForNewProject()
{
    pending_.reset();
    set_ = WindowPlacementGroupSet(callbacks_.captureDisplayedPlacement != nullptr ? callbacks_.captureDisplayedPlacement()
                                                                                  : Group{});
    notifyChanged();
}

void WindowPlacementGroupsCoordinator::selectForLoadedProject(ProjectFileV1& loaded)
{
    pending_.reset();
    const bool usedPreference = set_.resetFromProject(loaded.windowPlacementGroups,
                                                      windowPlacementGroupFromLegacyFields(loaded),
                                                      localSettings_.getPreferredWindowPlacementGroup());
    applyWindowPlacementGroupToLegacyFields(set_.active(), loaded);
    juce::Logger::writeToLog("[WindowPlacementGroups] load: " + juce::String((int) set_.groups().size())
                             + " group(s), active " + juce::String(set_.activeNumber())
                             + (usedPreference ? " (local preference)" : " (first group; preference unchanged)"));
    notifyChanged();
}

std::optional<std::vector<WindowPlacementGroupsCoordinator::Group>>
WindowPlacementGroupsCoordinator::groupsForProjectSave(const bool explicitSave)
{
    if (!explicitSave)
    {
        // Autosave: stored groups as they are (explicit operations kept, no capture, no preference).
        return set_.groups();
    }
    PendingCapture capture;
    capture.number = set_.activeNumber();
    capture.placement = callbacks_.captureDisplayedPlacement != nullptr
                            ? withMissingPartsFrom(callbacks_.captureDisplayedPlacement(), set_.active())
                            : set_.active();
    WindowPlacementGroupSet copy = set_;
    (void) copy.replacePlacement(capture.number, capture.placement);
    pending_ = capture;
    return copy.groups();
}

void WindowPlacementGroupsCoordinator::onSuccessfulExplicitSave()
{
    if (!pending_.has_value())
    {
        return;
    }
    const PendingCapture capture = *pending_;
    pending_.reset();
    if (set_.replacePlacement(capture.number, capture.placement))
    {
        localSettings_.setPreferredWindowPlacementGroup(capture.number);
        localSettings_.save();
    }
}

bool WindowPlacementGroupsCoordinator::selectGroup(const int number)
{
    // The group being left is NOT saved: its stored placement stays as it was.
    if (!set_.select(number))
    {
        return false;
    }
    if (callbacks_.applyPlacement != nullptr)
    {
        callbacks_.applyPlacement(set_.active());
    }
    notifyChanged();
    return true;
}

int WindowPlacementGroupsCoordinator::createGroupFromDisplayed()
{
    const int number = set_.create(callbacks_.captureDisplayedPlacement != nullptr
                                       ? withMissingPartsFrom(callbacks_.captureDisplayedPlacement(), set_.active())
                                       : set_.active());
    if (callbacks_.markProjectDirty != nullptr)
    {
        callbacks_.markProjectDirty();
    }
    notifyChanged();
    return number;
}

bool WindowPlacementGroupsCoordinator::renameGroup(const int number, const juce::String& name)
{
    if (!set_.rename(number, name))
    {
        return false;
    }
    if (callbacks_.markProjectDirty != nullptr)
    {
        callbacks_.markProjectDirty();
    }
    notifyChanged();
    return true;
}

WindowPlacementGroupSet::RemoveResult WindowPlacementGroupsCoordinator::deleteGroup(const int number)
{
    const WindowPlacementGroupSet::RemoveResult r = set_.remove(number);
    if (!r.removed)
    {
        return r;
    }
    if (pending_.has_value() && pending_->number == number)
    {
        pending_.reset();
    }
    if (r.activeChanged && callbacks_.applyPlacement != nullptr)
    {
        callbacks_.applyPlacement(set_.active());
    }
    if (callbacks_.markProjectDirty != nullptr)
    {
        callbacks_.markProjectDirty();
    }
    notifyChanged();
    return r;
}

std::vector<WindowPlacementGroupStrip::Item> WindowPlacementGroupsCoordinator::stripItems() const
{
    std::vector<WindowPlacementGroupStrip::Item> items;
    for (const Group& g : set_.groups())
    {
        WindowPlacementGroupStrip::Item it;
        it.number = g.number;
        it.name = g.name;
        it.active = (g.number == set_.activeNumber());
        items.push_back(it);
    }
    return items;
}

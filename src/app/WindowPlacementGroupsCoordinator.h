#pragma once

// =============================================================================
// WindowPlacementGroupsCoordinator — groups <-> windows, Save, Open, local preference, toolbar
// =============================================================================
//
// THREE KINDS OF STATE, KEPT APART
//   * Stored configuration: the project's groups (`WindowPlacementGroupSet`). Changes only by an
//     explicit group operation (create / rename / delete) or by a SUCCESSFUL explicit Save, which
//     captures the displayed windows into the ACTIVE group.
//   * Displayed state: the windows as they are now. Restoring a group (open, switch) fits the
//     stored placement to the screens present (`window_screen_fit`); moving or resizing a window
//     afterwards changes only what is displayed. Neither is written back into a group by itself.
//   * Local preference: `ui-layout.xml` remembers the preferred group number of this machine.
//     Only a successful explicit Save / Save As writes it; opening a project that lacks the
//     preferred number falls back to the first group WITHOUT touching the preference.
//
// SAVE PATHS
//   `groupsForProjectSave(true)` (Save / Save As) returns the groups with the active group's
//   placement captured from the displayed windows and keeps that capture PENDING; only
//   `onSuccessfulExplicitSave()` commits it into the set and writes the preference. A failed or
//   cancelled save never calls it, so nothing changes. `groupsForProjectSave(false)` (autosave)
//   returns the stored groups unchanged: the explicit group operations and the music are kept, a
//   screen fit is never captured and the preference is never changed.
//
// DIRTY / UNDO
//   Create, rename and delete mark the project dirty (savable project change) and are not part of
//   musical Undo. Switching groups and window moves follow the UI-layout policy: neither dirty nor
//   undoable.
//
// THREADING
//   [Message thread] only.
// =============================================================================

#include "app/WindowPlacementGroups.h"
#include "ui/WindowPlacementGroupStrip.h"

#include <functional>
#include <optional>
#include <vector>

class UiLayoutSettingsStore;

class WindowPlacementGroupsCoordinator
{
public:
    using Group = WindowPlacementGroupSet::Group;

    struct Callbacks
    {
        /// The displayed placement of the main window, mixer and MIDI editor (number/name ignored).
        std::function<Group()> captureDisplayedPlacement;
        /// Restore a group's placement on the windows (each window fitted to the screens present).
        std::function<void(const Group&)> applyPlacement;
        /// A savable project change (create / rename / delete).
        std::function<void()> markProjectDirty;
        /// Repaint / relayout the toolbar strip.
        std::function<void()> onGroupsChanged;
    };

    WindowPlacementGroupsCoordinator(UiLayoutSettingsStore& localSettings, Callbacks callbacks);

    // --- project lifecycle --------------------------------------------------------------------
    /// New (or closed) project: one group 1 holding the displayed placement. Not dirty.
    void resetForNewProject();
    /// Project load, before the windows are restored: builds the groups from the file (or group 1
    /// from the legacy window objects), picks the active group (local preference, else the first)
    /// and writes the active group's placement into `loaded`'s legacy window fields, which the
    /// existing restore code then applies (fitted). Never marks dirty, never changes the
    /// preference, never writes the project file.
    void selectForLoadedProject(ProjectFileV1& loaded);

    // --- save -----------------------------------------------------------------------------------
    [[nodiscard]] std::optional<std::vector<Group>> groupsForProjectSave(bool explicitSave);
    void onSuccessfulExplicitSave();

    // --- group operations (toolbar) ---------------------------------------------------------------
    /// Restore `number`'s placement and make it active. Clicking the active group does nothing.
    bool selectGroup(int number);
    /// New group from the displayed placement, made active. Returns its number.
    int createGroupFromDisplayed();
    bool renameGroup(int number, const juce::String& name);
    /// Refused for the last group. Deleting the active group restores the first remaining group.
    WindowPlacementGroupSet::RemoveResult deleteGroup(int number);

    [[nodiscard]] const WindowPlacementGroupSet& groups() const noexcept { return set_; }
    [[nodiscard]] std::vector<WindowPlacementGroupStrip::Item> stripItems() const;
    /// True while an explicit save's capture waits for the save's outcome (tests).
    [[nodiscard]] bool hasPendingExplicitCapture() const noexcept { return pending_.has_value(); }

private:
    struct PendingCapture
    {
        int number = 0;
        Group placement;
    };

    void notifyChanged();

    UiLayoutSettingsStore& localSettings_;
    Callbacks callbacks_;
    WindowPlacementGroupSet set_;
    std::optional<PendingCapture> pending_;
};

/// The legacy (pre-groups) window objects of `p` as one group: main window, mixer, MIDI editor.
[[nodiscard]] WindowPlacementGroupSet::Group windowPlacementGroupFromLegacyFields(const ProjectFileV1& p);
/// Overwrite `p`'s legacy window objects with `g`'s parts (parts `g` lacks are left as they are).
/// The main window's Follow flag and the mixer's section flags / heights are project settings, not
/// placement, and are kept.
void applyWindowPlacementGroupToLegacyFields(const WindowPlacementGroupSet::Group& g, ProjectFileV1& p);

#pragma once

// =============================================================================
// WindowPlacementGroups — a project's saved window placement groups (pure, message thread)
// =============================================================================
//
// ROLE IN THE ARCHITECTURE
//   A project carries one or more numbered window placement groups (main window, mixer, MIDI
//   editor: bounds and visibility). Exactly one group is active in the session. The machine-local
//   `ui-layout.xml` remembers only the preferred group NUMBER, so the same project opens with
//   Niclas's group on his large screens and Conny's group on his laptop. This class is the set
//   and its rules; `WindowPlacementGroupsCoordinator` connects it to the windows, Save and the UI.
//
// THE RULES
//   * At least one group always exists; exactly one is active.
//   * Numbers are stable positive integers. A new group gets (largest number) + 1; nothing is ever
//     renumbered. A number freed by deleting the largest group can therefore be given again.
//   * A group's stored placement changes only through `replacePlacement` (explicit Save of the
//     active group) or `create` (a new group from the displayed windows). Switching, screen
//     fitting and window moves never change it.
//   * Deleting the last group is refused. Deleting the active group makes the first remaining
//     group (lowest number) active; deleting an inactive group changes nothing else.
// =============================================================================

#include <optional>
#include <vector>

#include "io/ProjectFile.h"

class WindowPlacementGroupSet
{
public:
    using Group = ProjectFileWindowPlacementGroupV1;

    /// One group 1 with the given placement (its number and name are reset).
    explicit WindowPlacementGroupSet(Group initial = {});

    /// Load: the project's groups (or, when empty, `legacyGroup1` as group 1), the active group
    /// being `preferredNumber` when the project has it, else the first group. Returns true when
    /// the preferred number was used. Never changes the preference itself.
    bool resetFromProject(std::vector<Group> groups, const Group& legacyGroup1, std::optional<int> preferredNumber);

    [[nodiscard]] const std::vector<Group>& groups() const noexcept { return groups_; }
    [[nodiscard]] int activeNumber() const noexcept { return activeNumber_; }
    [[nodiscard]] const Group& active() const noexcept;
    [[nodiscard]] const Group* find(int number) const noexcept;
    [[nodiscard]] int nextNumber() const noexcept;

    /// Make `number` active. False (nothing changes) when unknown or already active.
    bool select(int number);
    /// Add a group holding `placement`, numbered `nextNumber()`, and make it active. Returns the number.
    int create(Group placement);
    /// Set the optional display name (trimmed). False when unknown or unchanged.
    bool rename(int number, const juce::String& name);

    struct RemoveResult
    {
        bool removed = false;
        /// True when the active group was removed: `newActive` became active.
        bool activeChanged = false;
        int newActive = 0;
    };
    /// Remove `number`; refused for the last group or an unknown number.
    RemoveResult remove(int number);
    /// Replace the stored placement of `number` (number and name kept). False when unknown.
    bool replacePlacement(int number, const Group& placement);

private:
    std::vector<Group> groups_;
    int activeNumber_ = 1;
};

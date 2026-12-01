#include "app/WindowPlacementGroups.h"

#include <algorithm>

namespace
{
    void sortByNumber(std::vector<WindowPlacementGroupSet::Group>& groups)
    {
        std::sort(groups.begin(), groups.end(), [](const auto& a, const auto& b) { return a.number < b.number; });
    }

    /// The placement parts of `from`, with `number` and `name` of `into` kept.
    [[nodiscard]] WindowPlacementGroupSet::Group withPlacementOf(const WindowPlacementGroupSet::Group& into,
                                                                 const WindowPlacementGroupSet::Group& from)
    {
        WindowPlacementGroupSet::Group g = from;
        g.number = into.number;
        g.name = into.name;
        return g;
    }
} // namespace

WindowPlacementGroupSet::WindowPlacementGroupSet(Group initial)
{
    initial.number = 1;
    initial.name = {};
    groups_.push_back(std::move(initial));
    activeNumber_ = 1;
}

bool WindowPlacementGroupSet::resetFromProject(std::vector<Group> groups,
                                               const Group& legacyGroup1,
                                               const std::optional<int> preferredNumber)
{
    groups.erase(std::remove_if(groups.begin(), groups.end(), [](const Group& g) { return g.number < 1; }), groups.end());
    sortByNumber(groups);
    groups.erase(std::unique(groups.begin(), groups.end(), [](const Group& a, const Group& b) { return a.number == b.number; }),
                 groups.end());
    if (groups.empty())
    {
        Group g = legacyGroup1;
        g.number = 1;
        g.name = {};
        groups.push_back(std::move(g));
    }
    groups_ = std::move(groups);
    if (preferredNumber.has_value() && find(*preferredNumber) != nullptr)
    {
        activeNumber_ = *preferredNumber;
        return true;
    }
    activeNumber_ = groups_.front().number;
    return false;
}

const WindowPlacementGroupSet::Group& WindowPlacementGroupSet::active() const noexcept
{
    const Group* g = find(activeNumber_);
    return g != nullptr ? *g : groups_.front();
}

const WindowPlacementGroupSet::Group* WindowPlacementGroupSet::find(const int number) const noexcept
{
    for (const Group& g : groups_)
    {
        if (g.number == number)
        {
            return &g;
        }
    }
    return nullptr;
}

int WindowPlacementGroupSet::nextNumber() const noexcept
{
    int highest = 0;
    for (const Group& g : groups_)
    {
        highest = std::max(highest, g.number);
    }
    return highest + 1;
}

bool WindowPlacementGroupSet::select(const int number)
{
    if (number == activeNumber_ || find(number) == nullptr)
    {
        return false;
    }
    activeNumber_ = number;
    return true;
}

int WindowPlacementGroupSet::create(Group placement)
{
    placement.number = nextNumber();
    placement.name = {};
    groups_.push_back(std::move(placement));
    sortByNumber(groups_);
    activeNumber_ = groups_.back().number;
    return activeNumber_;
}

bool WindowPlacementGroupSet::rename(const int number, const juce::String& name)
{
    for (Group& g : groups_)
    {
        if (g.number == number)
        {
            const juce::String trimmed = name.trim().substring(0, 64);
            if (trimmed == g.name)
            {
                return false;
            }
            g.name = trimmed;
            return true;
        }
    }
    return false;
}

WindowPlacementGroupSet::RemoveResult WindowPlacementGroupSet::remove(const int number)
{
    RemoveResult r;
    if (groups_.size() <= 1)
    {
        return r;
    }
    const auto it = std::find_if(groups_.begin(), groups_.end(), [number](const Group& g) { return g.number == number; });
    if (it == groups_.end())
    {
        return r;
    }
    groups_.erase(it);
    r.removed = true;
    if (number == activeNumber_)
    {
        activeNumber_ = groups_.front().number;
        r.activeChanged = true;
    }
    r.newActive = activeNumber_;
    return r;
}

bool WindowPlacementGroupSet::replacePlacement(const int number, const Group& placement)
{
    for (Group& g : groups_)
    {
        if (g.number == number)
        {
            g = withPlacementOf(g, placement);
            return true;
        }
    }
    return false;
}

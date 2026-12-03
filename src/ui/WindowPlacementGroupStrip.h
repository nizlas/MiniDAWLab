#pragma once

// =============================================================================
// WindowPlacementGroupStrip — the window placement group buttons right of the Solo memories
// =============================================================================
//
// ROLE
//   Main window toolbar: "WIN 1 2 Laptop 3 +". One button per window placement group of the
//   project, the active one lit, "+" last. The strip owns NO group state: the provider returns the
//   groups on every paint, and clicks / menu choices only report the group number — selection,
//   creation, renaming and deletion live in `WindowPlacementGroupsCoordinator`.
//
// GEOMETRY (narrow windows)
//   The layout helper gives the strip a fixed slice of the toolbar; the strip never paints or
//   reacts outside it. When everything does not fit it degrades in steps: caption dropped, names
//   dropped (number only, the name stays in the tooltip and the menu), then a compact form
//   "<active> ... +" where "..." opens a menu listing every group. The group number is always
//   visible on a button; a name is shown after it ("2 Laptop").
//
// INTERACTION
//   Left click on a group: select it (the coordinator ignores the active one). "+": new group.
//   Right click on a group: "Rename..." and, when more than one group exists, "Delete placement
//   group". Button text is ASCII ("..."), per the UI string rules.
//
// THREADING
//   [Message thread] only.
// =============================================================================

#include "ui/TrackStripButtonGlyphs.h"

#include <algorithm>
#include <functional>
#include <vector>
#include <juce_gui_basics/juce_gui_basics.h>

class WindowPlacementGroupStrip final : public juce::Component, public juce::TooltipClient
{
public:
    static constexpr int kButtonSidePx = 22;
    static constexpr int kButtonGapPx = 4;
    static constexpr int kCaptionWidthPx = 28;
    static constexpr int kNameMaxWidthPx = 84;
    static constexpr juce::uint32 kActiveFaceArgb = 0xff2f6f9f;

    struct Item
    {
        int number = 1;
        juce::String name;
        bool active = false;
    };

    std::function<std::vector<Item>()> itemsProvider;
    std::function<void(int number)> onSelectGroup;
    std::function<void()> onCreateGroup;
    std::function<void(int number)> onRenameGroup;
    std::function<void(int number)> onDeleteGroup;

    enum class CellKind
    {
        group,
        overflow,
        plus,
    };
    struct Cell
    {
        CellKind kind = CellKind::group;
        int number = 0;
        juce::String label;
        juce::Rectangle<int> bounds;
        bool active = false;
    };
    struct Layout
    {
        bool caption = false;
        bool names = false;
        bool compact = false;
        std::vector<Cell> cells;
    };

    WindowPlacementGroupStrip() { setRepaintsOnMouseActivity(true); }

    /// Width the strip would like for its current groups (caption, names, every button).
    [[nodiscard]] int preferredWidth() const { return layoutFor(currentItems(), 100000).widthUsed; }
    /// Narrowest useful width: compact form "<active> ... +" without caption.
    [[nodiscard]] static constexpr int minimumWidth() noexcept { return 3 * kButtonSidePx + 2 * kButtonGapPx; }

    [[nodiscard]] Layout currentLayout() const { return layoutFor(currentItems(), getWidth()).layout; }

    /// Geometry for tests: the group button of `number` (empty when not shown).
    [[nodiscard]] juce::Rectangle<int> groupButtonBounds(const int number) const
    {
        for (const Cell& c : currentLayout().cells)
        {
            if (c.kind == CellKind::group && c.number == number)
            {
                return c.bounds;
            }
        }
        return {};
    }
    [[nodiscard]] juce::Rectangle<int> plusButtonBounds() const { return firstCellOfKind(CellKind::plus); }
    [[nodiscard]] juce::Rectangle<int> overflowButtonBounds() const { return firstCellOfKind(CellKind::overflow); }

    /// Tooltip / menu text of a group: "Placement group 2 - Laptop" or "Placement group 2".
    [[nodiscard]] static juce::String describeGroup(const int number, const juce::String& name)
    {
        juce::String s = "Placement group " + juce::String(number);
        if (name.isNotEmpty())
        {
            s << " - " << name;
        }
        return s;
    }

    void paint(juce::Graphics& g) override
    {
        using namespace track_strip_glyphs;
        const Layout layout = currentLayout();
        const juce::Colour edge(kCtlNeutralEdgeArgb);
        const juce::Font font(juce::FontOptions().withHeight(11.0f));
        if (layout.caption)
        {
            g.setColour(juce::Colour(0xffb8bec6));
            g.setFont(font);
            g.drawFittedText("WIN", getLocalBounds().withWidth(kCaptionWidthPx), juce::Justification::centredLeft, 1);
        }
        const juce::Point<int> mouse = getMouseXYRelative();
        for (const Cell& c : layout.cells)
        {
            const bool hovered = isMouseOverOrDragging() && c.bounds.contains(mouse);
            drawStandardStripButtonFace(g, c.bounds.toFloat(), juce::Colour(c.active ? kActiveFaceArgb : kNeutralFaceArgb), edge,
                                        hovered);
            const juce::Colour textColour(c.active ? 0xfff8f8ff : kGlyphOffLetterArgb);
            if (c.bounds.getWidth() <= kButtonSidePx)
            {
                drawStripLetter(g, c.bounds, c.label, textColour);
            }
            else
            {
                g.setColour(textColour);
                g.setFont(font);
                g.drawText(c.label, c.bounds.reduced(5, 0), juce::Justification::centred, true);
            }
        }
    }

    void mouseDown(const juce::MouseEvent& e) override
    {
        const Layout layout = currentLayout();
        for (const Cell& c : layout.cells)
        {
            if (!c.bounds.contains(e.getPosition()))
            {
                continue;
            }
            if (e.mods.isPopupMenu())
            {
                if (c.kind == CellKind::group)
                {
                    showGroupMenu(c.number);
                }
                return;
            }
            switch (c.kind)
            {
                case CellKind::group:
                    if (onSelectGroup != nullptr)
                    {
                        onSelectGroup(c.number);
                    }
                    break;
                case CellKind::plus:
                    if (onCreateGroup != nullptr)
                    {
                        onCreateGroup();
                    }
                    break;
                case CellKind::overflow:
                    showOverflowMenu();
                    break;
            }
            repaint();
            return;
        }
    }

    juce::String getTooltip() override
    {
        const juce::Point<int> mouse = getMouseXYRelative();
        const auto items = currentItems();
        for (const Cell& c : currentLayout().cells)
        {
            if (!c.bounds.contains(mouse))
            {
                continue;
            }
            switch (c.kind)
            {
                case CellKind::plus: return "New placement group from the current windows";
                case CellKind::overflow: return "All placement groups";
                case CellKind::group:
                    for (const Item& it : items)
                    {
                        if (it.number == c.number)
                        {
                            return describeGroup(it.number, it.name) + " (right-click to rename or delete)";
                        }
                    }
                    break;
            }
        }
        return {};
    }

private:
    struct Computed
    {
        Layout layout;
        int widthUsed = 0;
    };

    [[nodiscard]] std::vector<Item> currentItems() const
    {
        return itemsProvider != nullptr ? itemsProvider() : std::vector<Item>{};
    }

    [[nodiscard]] juce::Rectangle<int> firstCellOfKind(const CellKind kind) const
    {
        for (const Cell& c : currentLayout().cells)
        {
            if (c.kind == kind)
            {
                return c.bounds;
            }
        }
        return {};
    }

    [[nodiscard]] static int labelWidth(const juce::String& label)
    {
        if (label.length() <= 2)
        {
            return kButtonSidePx;
        }
        const juce::Font font(juce::FontOptions().withHeight(11.0f));
        return juce::jlimit(kButtonSidePx, kNameMaxWidthPx + 24, juce::GlyphArrangement::getStringWidthInt(font, label) + 12);
    }

    [[nodiscard]] static juce::String labelFor(const Item& it, const bool withName)
    {
        if (!withName || it.name.isEmpty())
        {
            return juce::String(it.number);
        }
        return juce::String(it.number) + " " + it.name;
    }

    /// Lays out caption / names / compact for `width`, most complete form first.
    [[nodiscard]] Computed layoutFor(const std::vector<Item>& items, const int width) const
    {
        const int h = getHeight() > 0 ? getHeight() : kButtonSidePx;
        const int side = juce::jmin(kButtonSidePx, h);
        const int top = h / 2 - side / 2;
        const auto build = [&](const bool caption, const bool names) {
            Computed c;
            c.layout.caption = caption;
            c.layout.names = names;
            int x = caption ? kCaptionWidthPx + kButtonGapPx : 0;
            for (const Item& it : items)
            {
                Cell cell;
                cell.kind = CellKind::group;
                cell.number = it.number;
                cell.active = it.active;
                cell.label = labelFor(it, names);
                const int w = labelWidth(cell.label);
                cell.bounds = juce::Rectangle<int>(x, top, w, side);
                x += w + kButtonGapPx;
                c.layout.cells.push_back(cell);
            }
            Cell plus;
            plus.kind = CellKind::plus;
            plus.label = "+";
            plus.bounds = juce::Rectangle<int>(x, top, kButtonSidePx, side);
            c.layout.cells.push_back(plus);
            c.widthUsed = x + kButtonSidePx;
            return c;
        };
        for (const bool caption : { true, false })
        {
            for (const bool names : { true, false })
            {
                Computed c = build(caption, names);
                if (c.widthUsed <= width)
                {
                    return c;
                }
            }
        }
        // Compact: the active group, "..." (every group in a menu) and "+".
        Computed c;
        c.layout.compact = true;
        int x = 0;
        for (const Item& it : items)
        {
            if (it.active)
            {
                Cell cell;
                cell.kind = CellKind::group;
                cell.number = it.number;
                cell.active = true;
                cell.label = labelFor(it, false);
                cell.bounds = juce::Rectangle<int>(x, top, labelWidth(cell.label), side);
                x += cell.bounds.getWidth() + kButtonGapPx;
                c.layout.cells.push_back(cell);
                break;
            }
        }
        Cell more;
        more.kind = CellKind::overflow;
        more.label = "...";
        more.bounds = juce::Rectangle<int>(x, top, kButtonSidePx, side);
        x += kButtonSidePx + kButtonGapPx;
        c.layout.cells.push_back(more);
        Cell plus;
        plus.kind = CellKind::plus;
        plus.label = "+";
        plus.bounds = juce::Rectangle<int>(x, top, kButtonSidePx, side);
        c.layout.cells.push_back(plus);
        c.widthUsed = x + kButtonSidePx;
        // Never paint or hit-test outside the strip.
        const juce::Rectangle<int> local(0, 0, juce::jmax(0, width), h);
        auto& cells = c.layout.cells;
        cells.erase(std::remove_if(cells.begin(), cells.end(),
                                   [&local](const Cell& cell) { return !local.contains(cell.bounds); }),
                    cells.end());
        return c;
    }

    void showGroupMenu(const int number)
    {
        const auto items = currentItems();
        juce::PopupMenu menu;
        menu.addSectionHeader(describeGroup(number, nameOf(items, number)));
        menu.addItem(1, "Rename...");
        menu.addItem(2, "Delete placement group", items.size() > 1);
        const juce::Component::SafePointer<WindowPlacementGroupStrip> safe(this);
        menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(this), [safe, number](const int result) {
            if (safe == nullptr)
            {
                return;
            }
            if (result == 1 && safe->onRenameGroup != nullptr)
            {
                safe->onRenameGroup(number);
            }
            else if (result == 2 && safe->onDeleteGroup != nullptr)
            {
                safe->onDeleteGroup(number);
            }
            safe->repaint();
        });
    }

    void showOverflowMenu()
    {
        // Menu ids by list position (group numbers can be large): select 1.., rename 10001..,
        // delete 20001.., new group 30000.
        const auto items = currentItems();
        std::vector<int> numbers;
        juce::PopupMenu menu;
        for (const Item& it : items)
        {
            const int index = (int) numbers.size();
            numbers.push_back(it.number);
            juce::PopupMenu sub;
            sub.addItem(10001 + index, "Rename...");
            sub.addItem(20001 + index, "Delete placement group", items.size() > 1);
            menu.addItem(1 + index, describeGroup(it.number, it.name), true, it.active);
            menu.addSubMenu("Edit group " + juce::String(it.number), sub);
        }
        menu.addSeparator();
        menu.addItem(30000, "New placement group");
        const juce::Component::SafePointer<WindowPlacementGroupStrip> safe(this);
        menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(this), [safe, numbers](const int result) {
            if (safe == nullptr || result <= 0)
            {
                return;
            }
            const auto numberAt = [&numbers](const int index) { return index >= 0 && index < (int) numbers.size() ? numbers[(size_t) index] : 0; };
            if (result == 30000)
            {
                if (safe->onCreateGroup != nullptr)
                {
                    safe->onCreateGroup();
                }
            }
            else if (result > 20000)
            {
                if (safe->onDeleteGroup != nullptr && numberAt(result - 20001) > 0)
                {
                    safe->onDeleteGroup(numberAt(result - 20001));
                }
            }
            else if (result > 10000)
            {
                if (safe->onRenameGroup != nullptr && numberAt(result - 10001) > 0)
                {
                    safe->onRenameGroup(numberAt(result - 10001));
                }
            }
            else if (safe->onSelectGroup != nullptr && numberAt(result - 1) > 0)
            {
                safe->onSelectGroup(numberAt(result - 1));
            }
            safe->repaint();
        });
    }

    [[nodiscard]] static juce::String nameOf(const std::vector<Item>& items, const int number)
    {
        for (const Item& it : items)
        {
            if (it.number == number)
            {
                return it.name;
            }
        }
        return {};
    }

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(WindowPlacementGroupStrip)
};

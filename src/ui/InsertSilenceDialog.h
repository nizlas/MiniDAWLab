#pragma once

// =============================================================================
// InsertSilenceDialog — "Insert silence" input: before which bar, how many bars
// =============================================================================
//
// ROLE
//   The one dialog both entry points open (ruler right-click, Edit > Insert silence...). It only
//   collects and validates two integers and shows what will happen; the owner supplies the
//   description and runs the production command (`InsertSilenceCommand`) on Insert. Cancel, Escape,
//   closing the window and invalid input change nothing in the project.
//
// FIELDS
//   "Insert before bar": integer >= 1 (suggested by the owner). "Number of bars": integer >= 1,
//   default 1. Digits only; Insert is enabled only for valid input. Strings are ASCII.
//
// THREADING
//   [Message thread] only.
// =============================================================================

#include <functional>
#include <optional>

#include <juce_gui_basics/juce_gui_basics.h>

class InsertSilenceDialog final : public juce::Component
{
public:
    struct Callbacks
    {
        /// Text of the summary line for valid input ("Insert 4 bars before bar 17. ...").
        std::function<juce::String(int beforeBar, int barCount)> describe;
        /// Valid input changed (marker preview), or nullopt when the input is invalid.
        std::function<void(std::optional<int> beforeBar, int barCount)> previewChanged;
        /// Insert pressed with valid input. Return true to close the dialog.
        std::function<bool(int beforeBar, int barCount)> insert;
        /// The dialog closes (after Insert, Cancel, Escape or the close button).
        std::function<void()> closed;
    };

    InsertSilenceDialog(int suggestedBar, Callbacks callbacks);
    ~InsertSilenceDialog() override;

    void resized() override;
    bool keyPressed(const juce::KeyPress& key) override;

    /// Parsed input; nullopt when a field is empty, not a number or below 1.
    [[nodiscard]] std::optional<int> beforeBar() const;
    [[nodiscard]] std::optional<int> barCount() const;
    [[nodiscard]] juce::String summaryText() const { return summary_.getText(); }
    [[nodiscard]] bool insertEnabled() const { return insertButton_.isEnabled(); }

    /// Field access for tests and the owner (the same editors the user types into).
    juce::TextEditor& beforeBarEditor() noexcept { return beforeBarEditor_; }
    juce::TextEditor& barCountEditor() noexcept { return barCountEditor_; }
    /// Re-read both fields: validation, summary and preview (runs on every text change).
    void refresh() { inputChanged(); }
    /// The buttons' actions (also what a click does).
    void pressInsert();
    void pressCancel();

    /// Show as a modal dialog over `parent` (async; deletes itself on close).
    static void launch(juce::Component* parent, int suggestedBar, Callbacks callbacks);

    static constexpr int kMaxDigits = 6;

private:
    void inputChanged();
    void closeDialog();

    Callbacks callbacks_;
    juce::Label beforeBarLabel_ { {}, "Insert before bar" };
    juce::TextEditor beforeBarEditor_;
    juce::Label barCountLabel_ { {}, "Number of bars" };
    juce::TextEditor barCountEditor_;
    juce::Label summary_;
    juce::TextButton insertButton_ { "Insert" };
    juce::TextButton cancelButton_ { "Cancel" };
    bool closing_ = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(InsertSilenceDialog)
};

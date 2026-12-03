#include "ui/InsertSilenceDialog.h"

namespace
{
    [[nodiscard]] std::optional<int> parsePositiveInt(const juce::String& text)
    {
        const juce::String t = text.trim();
        if (t.isEmpty() || !t.containsOnly("0123456789") || t.length() > InsertSilenceDialog::kMaxDigits)
        {
            return std::nullopt;
        }
        const int v = t.getIntValue();
        if (v < 1)
        {
            return std::nullopt;
        }
        return v;
    }

    void setUpNumberEditor(juce::TextEditor& editor, const juce::String& initial)
    {
        editor.setInputRestrictions(InsertSilenceDialog::kMaxDigits, "0123456789");
        editor.setJustification(juce::Justification::centredLeft);
        editor.setText(initial, juce::dontSendNotification);
        editor.setSelectAllWhenFocused(true);
    }
} // namespace

InsertSilenceDialog::InsertSilenceDialog(const int suggestedBar, Callbacks callbacks)
    : callbacks_(std::move(callbacks))
{
    for (juce::Label* l : { &beforeBarLabel_, &barCountLabel_ })
    {
        l->setJustificationType(juce::Justification::centredLeft);
        addAndMakeVisible(*l);
    }
    setUpNumberEditor(beforeBarEditor_, juce::String(juce::jmax(1, suggestedBar)));
    setUpNumberEditor(barCountEditor_, "1");
    addAndMakeVisible(beforeBarEditor_);
    addAndMakeVisible(barCountEditor_);
    summary_.setJustificationType(juce::Justification::topLeft);
    summary_.setMinimumHorizontalScale(1.0f);
    addAndMakeVisible(summary_);
    addAndMakeVisible(insertButton_);
    addAndMakeVisible(cancelButton_);
    beforeBarEditor_.onTextChange = [this] { inputChanged(); };
    barCountEditor_.onTextChange = [this] { inputChanged(); };
    beforeBarEditor_.onReturnKey = [this] { pressInsert(); };
    barCountEditor_.onReturnKey = [this] { pressInsert(); };
    beforeBarEditor_.onEscapeKey = [this] { pressCancel(); };
    barCountEditor_.onEscapeKey = [this] { pressCancel(); };
    insertButton_.onClick = [this] { pressInsert(); };
    cancelButton_.onClick = [this] { pressCancel(); };
    setWantsKeyboardFocus(true);
    setSize(420, 168);
    inputChanged();
}

InsertSilenceDialog::~InsertSilenceDialog()
{
    // Make sure the owner's preview marker goes away however the window was closed.
    if (!closing_ && callbacks_.closed != nullptr)
    {
        callbacks_.closed();
    }
}

void InsertSilenceDialog::resized()
{
    auto area = getLocalBounds().reduced(14, 12);
    constexpr int rowH = 26;
    constexpr int labelW = 140;
    auto row1 = area.removeFromTop(rowH);
    beforeBarLabel_.setBounds(row1.removeFromLeft(labelW));
    beforeBarEditor_.setBounds(row1.removeFromLeft(90));
    area.removeFromTop(8);
    auto row2 = area.removeFromTop(rowH);
    barCountLabel_.setBounds(row2.removeFromLeft(labelW));
    barCountEditor_.setBounds(row2.removeFromLeft(90));
    area.removeFromTop(8);
    auto buttons = area.removeFromBottom(28);
    cancelButton_.setBounds(buttons.removeFromRight(90));
    buttons.removeFromRight(8);
    insertButton_.setBounds(buttons.removeFromRight(90));
    summary_.setBounds(area);
}

bool InsertSilenceDialog::keyPressed(const juce::KeyPress& key)
{
    if (key == juce::KeyPress::escapeKey)
    {
        pressCancel();
        return true;
    }
    if (key == juce::KeyPress::returnKey)
    {
        pressInsert();
        return true;
    }
    return false;
}

std::optional<int> InsertSilenceDialog::beforeBar() const
{
    return parsePositiveInt(beforeBarEditor_.getText());
}

std::optional<int> InsertSilenceDialog::barCount() const
{
    return parsePositiveInt(barCountEditor_.getText());
}

void InsertSilenceDialog::inputChanged()
{
    const std::optional<int> bar = beforeBar();
    const std::optional<int> count = barCount();
    const bool valid = bar.has_value() && count.has_value();
    insertButton_.setEnabled(valid);
    if (!bar.has_value())
    {
        summary_.setText("Enter a bar number of 1 or more.", juce::dontSendNotification);
    }
    else if (!count.has_value())
    {
        summary_.setText("Enter a number of bars of 1 or more.", juce::dontSendNotification);
    }
    else
    {
        summary_.setText(callbacks_.describe != nullptr ? callbacks_.describe(*bar, *count) : juce::String(),
                         juce::dontSendNotification);
    }
    if (callbacks_.previewChanged != nullptr)
    {
        callbacks_.previewChanged(valid ? bar : std::nullopt, count.value_or(1));
    }
}

void InsertSilenceDialog::pressInsert()
{
    const std::optional<int> bar = beforeBar();
    const std::optional<int> count = barCount();
    if (!bar.has_value() || !count.has_value() || callbacks_.insert == nullptr)
    {
        return; // invalid input: nothing happens
    }
    if (callbacks_.insert(*bar, *count))
    {
        closeDialog();
    }
}

void InsertSilenceDialog::pressCancel()
{
    closeDialog();
}

void InsertSilenceDialog::closeDialog()
{
    if (closing_)
    {
        return;
    }
    closing_ = true;
    if (callbacks_.closed != nullptr)
    {
        callbacks_.closed();
    }
    if (auto* dw = findParentComponentOfClass<juce::DialogWindow>())
    {
        dw->exitModalState(0);
    }
}

void InsertSilenceDialog::launch(juce::Component* parent, const int suggestedBar, Callbacks callbacks)
{
    juce::DialogWindow::LaunchOptions options;
    auto* content = new InsertSilenceDialog(suggestedBar, std::move(callbacks));
    options.content.setOwned(content);
    options.dialogTitle = "Insert silence";
    options.componentToCentreAround = parent;
    options.escapeKeyTriggersCloseButton = true;
    options.useNativeTitleBar = true;
    options.resizable = false;
    options.dialogBackgroundColour = juce::LookAndFeel::getDefaultLookAndFeel().findColour(
        juce::ResizableWindow::backgroundColourId);
    if (juce::DialogWindow* window = options.launchAsync())
    {
        juce::ignoreUnused(window);
        content->beforeBarEditor_.grabKeyboardFocus();
    }
}

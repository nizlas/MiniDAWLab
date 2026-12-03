#pragma once

// =============================================================================
// WindowOwnership — keep one DAL window in front of another DAL window (not of other programs)
// =============================================================================
//
// ROLE
//   "Keep on top" for the MIDI editor: the editor stays in front of DAL's main window while the
//   user clicks and types in the arrangement, but it is NOT a global always-on-top window: when
//   the user switches to another program, that program covers both DAL windows.
//
// HOW (Windows)
//   The editor becomes an OWNED window of the main window (the owner is set on the native window
//   with GWLP_HWNDPARENT; no WS_CHILD, no WS_EX_TOPMOST). Windows itself then keeps an owned window
//   above its owner in the z-order, hides it while the owner is minimised and shows it again on
//   restore, without activating it: no timer, no polling, no toFront calls, no focus stealing.
//   DAL's dialogs and file choosers are separate (or owner-owned) windows that come to the front
//   when shown, so the editor never hides them. Clearing the owner restores normal behaviour.
//
// LIFETIME
//   The relation lives on the native windows, so the caller re-applies it whenever the editor gets
//   a new native peer (`ExperimentalMidiEditorWindow::addToDesktop`). The owner is DAL's main
//   window, which outlives the editor (the editor is closed / destroyed first on shutdown).
//
// OTHER PLATFORMS
//   No-op (returns false): the editor behaves as a normal window. The code still builds.
// =============================================================================

#include <juce_gui_basics/juce_gui_basics.h>

namespace window_ownership
{
    /// Make `window` an owned window of `owner` (owner non-null), or a normal window again
    /// (owner null). Both must be on the desktop (have a native peer). Returns true when the
    /// relation is now as requested. Does not move, resize, show, activate or focus anything.
    bool setOwner(juce::Component& window, juce::Component* owner);

    /// Native diagnostics for tests (Windows; false / null elsewhere).
    [[nodiscard]] void* ownerHandleOf(juce::Component& window);
    [[nodiscard]] void* nativeHandleOf(juce::Component& window);
    [[nodiscard]] bool isGloballyTopmost(juce::Component& window);
    [[nodiscard]] bool isNativeWindowVisible(juce::Component& window);
    /// True when `upper` is above `lower` in the desktop z-order.
    [[nodiscard]] bool isAbove(juce::Component& upper, juce::Component& lower);
    [[nodiscard]] void* foregroundWindowHandle();
} // namespace window_ownership

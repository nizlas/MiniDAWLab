#include "app/ProjectMainWindowBounds.h"

#include <juce_gui_basics/juce_gui_basics.h>

#include "ui/WindowScreenFit.h"

const char* describeWindowBoundsRestoreOutcome(const ProjectWindowBoundsRestoreOutcome o) noexcept
{
    switch (o)
    {
        case ProjectWindowBoundsRestoreOutcome::restoredAsSaved: return "as-saved";
        case ProjectWindowBoundsRestoreOutcome::clampedToDisplay: return "clamped";
        case ProjectWindowBoundsRestoreOutcome::centredOffscreenFallback: break;
    }
    return "centred-offscreen-fallback";
}

std::optional<ProjectFileMainWindowBoundsV1> captureProjectWindowBoundsForProjectSave(
    juce::DocumentWindow& w) noexcept
{
    if (w.isMinimised())
    {
        // Iconic windows report junk screen bounds; keep whatever was remembered before.
        return std::nullopt;
    }
    const juce::Rectangle<int> r = w.getScreenBounds();
    if (r.getWidth() < 1 || r.getHeight() < 1)
    {
        return std::nullopt;
    }
    if (r.getWidth() > 10000 || r.getHeight() > 10000)
    {
        return std::nullopt;
    }
    ProjectFileMainWindowBoundsV1 b;
    b.x = r.getX();
    b.y = r.getY();
    b.width = r.getWidth();
    b.height = r.getHeight();
    b.maximized = w.isFullScreen();
    return b;
}

ProjectWindowBoundsRestoreOutcome applyProjectWindowBoundsClamped(
    juce::DocumentWindow& w, const ProjectFileMainWindowBoundsV1& b) noexcept
{
    const auto relayoutAndRepaint = [&w]() noexcept {
        if (auto* c = w.getContentComponent())
        {
            c->repaint();
        }
        w.repaint();
    };
    const auto reapplyMaximizedIfSaved = [&w, &b]() noexcept {
        if (b.maximized && !w.isFullScreen())
        {
            w.setFullScreen(true);
        }
    };

    // A previously maximized window must not stay maximized while we reposition it, or setBounds
    // is ignored by the native window.
    if (w.isFullScreen())
    {
        w.setFullScreen(false);
    }

    // Saved size, sanity-capped; then fitted to the screens present now (window_screen_fit): the
    // whole native frame, title bar included, must lie inside one display's work area. A resizable
    // window shrinks when needed (never below its minimum size). This changes only what is shown;
    // the stored placement is left as it was.
    const int width = juce::jlimit(1, 10000, b.width);
    const int height = juce::jlimit(1, 10000, b.height);
    const juce::Rectangle<int> proposed(b.x, b.y, width, height);
    int primary = 0;
    const auto areas = window_screen_fit::currentWorkAreas(primary);
    bool overlapsAnyDisplay = false;
    for (const auto& a : areas)
    {
        overlapsAnyDisplay = overlapsAnyDisplay || !proposed.getIntersection(a).isEmpty();
    }
    const window_screen_fit::FitResult fit = window_screen_fit::fitForWindow(w, proposed);
    window_screen_fit::applyFitToWindow(w, fit);
    reapplyMaximizedIfSaved();
    relayoutAndRepaint();
    if (!overlapsAnyDisplay)
    {
        return ProjectWindowBoundsRestoreOutcome::centredOffscreenFallback;
    }
    const bool changed = fit.moved || fit.shrunk || width != b.width || height != b.height;
    return changed ? ProjectWindowBoundsRestoreOutcome::clampedToDisplay
                   : ProjectWindowBoundsRestoreOutcome::restoredAsSaved;
}

std::optional<ProjectFileMainWindowBoundsV1> captureProjectMainWindowBoundsForProjectSave(
    juce::DocumentWindow& w) noexcept
{
    return captureProjectWindowBoundsForProjectSave(w);
}

void applyLoadedProjectMainWindowBounds(juce::DocumentWindow& w,
                                        const ProjectFileV1& projectFile) noexcept
{
    if (!projectFile.hasMainWindowBounds)
    {
        return;
    }
    (void)applyProjectWindowBoundsClamped(w, projectFile.mainWindowBounds);
}

#pragma once

// =============================================================================
// WindowScreenFit — keep a top-level window's title bar and edges on the screens present now
// =============================================================================
//
// ROLE
//   A project made on large screens opens on a laptop; an extra screen may be disconnected; the
//   taskbar and DPI decide the usable work area. Every window DAL restores or shows (main window,
//   mixer, MIDI editor, plugin editors) goes through `fitClientBounds` so its whole native frame —
//   title bar and resize borders included — lies inside one display's work area (`userArea`).
//
// RULES (pure `fitClientBounds`)
//   * Target display: the one the window (frame included) overlaps most; when it overlaps none
//     (a disconnected screen) the window is centred on the primary display.
//   * Shrink only when allowed (resizable windows), not below the window's minimum client size —
//     unless that minimum is larger than the work area: then the minimum becomes half the work area
//     in that dimension (`minimumCapped`) and the caller lowers the window's minimum, so it can still be resized.
//   * Then move so the frame lies inside the work area. When the frame is still larger than the
//     area (a fixed-size plugin editor, or a minimum size larger than the screen) the frame's
//     top-left corner is placed at the area's top-left, so the title bar is always reachable.
//   * Logical (DPI-independent) px throughout, as `juce::Displays` reports them.
//
// SCOPE
//   Fitting changes only what is displayed. Callers never write the fitted bounds back into a
//   project's stored placement; only an explicit Save captures what is displayed.
//
// THREADING
//   [Message thread] for the Desktop wrappers; `fitClientBounds` is pure.
// =============================================================================

#include <juce_gui_basics/juce_gui_basics.h>

#include <vector>

namespace window_screen_fit
{
    struct FitResult
    {
        juce::Rectangle<int> clientBounds;
        bool moved = false;
        bool shrunk = false;
        /// The frame is still larger than the work area (only a window that may not shrink).
        bool largerThanWorkArea = false;
        /// The window's minimum client size was larger than the work area allows; the fit used
        /// `effectiveMinimum` instead, and the caller lowers the window's minimum to it so the user
        /// can still reach and resize the window (`applyFitToWindow`).
        bool minimumCapped = false;
        juce::Point<int> effectiveMinimum;
    };

    /// Pure fit of `client` (screen coordinates, logical px) with native `frame` around it.
    [[nodiscard]] inline FitResult fitClientBounds(const juce::Rectangle<int> client,
                                                   const juce::BorderSize<int> frame,
                                                   const std::vector<juce::Rectangle<int>>& workAreas,
                                                   const int primaryIndex,
                                                   const int minClientWidth,
                                                   const int minClientHeight,
                                                   const bool allowShrink)
    {
        FitResult r;
        r.clientBounds = client;
        if (workAreas.empty() || client.getWidth() < 1 || client.getHeight() < 1)
        {
            return r;
        }
        const juce::Rectangle<int> outer = frame.addedTo(client);
        int bestIndex = -1;
        long long bestArea = 0;
        for (int i = 0; i < (int) workAreas.size(); ++i)
        {
            const juce::Rectangle<int> inter = outer.getIntersection(workAreas[(size_t) i]);
            const long long area = (long long) inter.getWidth() * (long long) inter.getHeight();
            if (area > bestArea)
            {
                bestArea = area;
                bestIndex = i;
            }
        }
        juce::Rectangle<int> start = outer;
        if (bestIndex < 0)
        {
            // On no screen (e.g. saved on a screen that is disconnected now): centre on the primary.
            bestIndex = juce::jlimit(0, (int) workAreas.size() - 1, primaryIndex);
            start.setCentre(workAreas[(size_t) bestIndex].getCentre());
        }
        const juce::Rectangle<int> ua = workAreas[(size_t) bestIndex];

        int minOuterW = juce::jmax(1, minClientWidth) + frame.getLeftAndRight();
        int minOuterH = juce::jmax(1, minClientHeight) + frame.getTopAndBottom();
        int w = outer.getWidth();
        int h = outer.getHeight();
        if (allowShrink)
        {
            // A minimum larger than the work area is capped to it: the whole frame, title bar and
            // every resize border stay on screen (the window's own minimum is lowered by the caller).
            // In a dimension that does not fit, the new minimum is half the work area, so the
            // window still fills the screen but can be resized smaller as well.
            if (minOuterW > ua.getWidth() || minOuterH > ua.getHeight())
            {
                if (minOuterW > ua.getWidth())
                {
                    minOuterW = juce::jmax(frame.getLeftAndRight() + 1, ua.getWidth() / 2);
                }
                if (minOuterH > ua.getHeight())
                {
                    minOuterH = juce::jmax(frame.getTopAndBottom() + 1, ua.getHeight() / 2);
                }
                r.minimumCapped = true;
            }
            w = juce::jlimit(minOuterW, juce::jmax(minOuterW, ua.getWidth()), w);
            h = juce::jlimit(minOuterH, juce::jmax(minOuterH, ua.getHeight()), h);
        }
        r.effectiveMinimum = { juce::jmax(1, minOuterW - frame.getLeftAndRight()), juce::jmax(1, minOuterH - frame.getTopAndBottom()) };
        r.shrunk = (w < outer.getWidth() || h < outer.getHeight());
        r.largerThanWorkArea = (w > ua.getWidth() || h > ua.getHeight());
        const int x = w <= ua.getWidth() ? juce::jlimit(ua.getX(), ua.getRight() - w, start.getX()) : ua.getX();
        const int y = h <= ua.getHeight() ? juce::jlimit(ua.getY(), ua.getBottom() - h, start.getY()) : ua.getY();
        r.moved = (x != outer.getX() || y != outer.getY());
        r.clientBounds = frame.subtractedFrom(juce::Rectangle<int>(x, y, w, h));
        return r;
    }

    /// Native title bar + resize borders of a Windows 10/11 window at the logical scale, used before
    /// a window has a native peer to ask.
    [[nodiscard]] inline juce::BorderSize<int> estimatedNativeFrame() noexcept { return juce::BorderSize<int>(31, 8, 8, 8); }

    /// Work areas of the displays connected now, and the primary display's index.
    inline std::vector<juce::Rectangle<int>> currentWorkAreas(int& primaryIndex)
    {
        std::vector<juce::Rectangle<int>> areas;
        primaryIndex = 0;
        const juce::Displays& displays = juce::Desktop::getInstance().getDisplays();
        for (const auto& d : displays.displays)
        {
            if (d.isMain)
            {
                primaryIndex = (int) areas.size();
            }
            areas.push_back(d.userArea);
        }
        return areas;
    }

    /// The native frame around `w`'s client area: the peer's when on the desktop, else an estimate
    /// for a native title bar (Windows 10/11 at the logical scale), else none (JUCE-drawn title bar
    /// is inside the bounds).
    [[nodiscard]] inline juce::BorderSize<int> frameFor(const juce::ResizableWindow& w)
    {
        if (auto* peer = w.getPeer())
        {
            if (const auto f = peer->getFrameSizeIfPresent())
            {
                return *f;
            }
        }
        if (const auto* dw = dynamic_cast<const juce::DocumentWindow*>(&w); dw != nullptr && dw->isUsingNativeTitleBar())
        {
            return estimatedNativeFrame();
        }
        return {};
    }

    /// Fit `client` for window `w` against the screens present now (does not move the window).
    [[nodiscard]] inline FitResult fitForWindow(const juce::ResizableWindow& w, const juce::Rectangle<int> client)
    {
        int primary = 0;
        const auto areas = currentWorkAreas(primary);
        int minW = 1;
        int minH = 1;
        if (auto* c = const_cast<juce::ResizableWindow&>(w).getConstrainer())
        {
            minW = c->getMinimumWidth();
            minH = c->getMinimumHeight();
        }
        return fitClientBounds(client, frameFor(w), areas, primary, minW, minH, w.isResizable());
    }

    /// Apply a fit: lower the window's minimum first when it was capped (so the constrainer never
    /// pushes the window back off screen), then set the bounds.
    inline void applyFitToWindow(juce::ResizableWindow& w, const FitResult& r)
    {
        if (r.minimumCapped)
        {
            if (auto* c = w.getConstrainer())
            {
                c->setMinimumSize(juce::jmin(c->getMinimumWidth(), r.effectiveMinimum.x),
                                  juce::jmin(c->getMinimumHeight(), r.effectiveMinimum.y));
            }
            juce::Logger::writeToLog("[WindowFit] " + w.getName() + ": minimum size lowered to "
                                     + juce::String(r.effectiveMinimum.x) + "x" + juce::String(r.effectiveMinimum.y)
                                     + " to fit the screen work area");
        }
        if (r.clientBounds != w.getBounds())
        {
            w.setBounds(r.clientBounds);
        }
    }

    /// Largest client size `w` can have on the display it overlaps most (work area minus frame).
    [[nodiscard]] inline juce::Point<int> maxClientSizeFor(const juce::ResizableWindow& w)
    {
        int primary = 0;
        const auto areas = currentWorkAreas(primary);
        if (areas.empty())
        {
            return { 10000, 10000 };
        }
        const juce::BorderSize<int> frame = frameFor(w);
        const juce::Rectangle<int> outer = frame.addedTo(w.getBounds());
        juce::Rectangle<int> best = areas[(size_t) juce::jlimit(0, (int) areas.size() - 1, primary)];
        long long bestArea = 0;
        for (const auto& a : areas)
        {
            const auto inter = outer.getIntersection(a);
            const long long area = (long long) inter.getWidth() * inter.getHeight();
            if (area > bestArea)
            {
                bestArea = area;
                best = a;
            }
        }
        return { juce::jmax(1, best.getWidth() - frame.getLeftAndRight()), juce::jmax(1, best.getHeight() - frame.getTopAndBottom()) };
    }

    /// Fit `w`'s current bounds and apply them when they change; logs when a fixed-size window is
    /// larger than the work area (DAL cannot resize such a plugin editor).
    inline FitResult fitWindowInPlace(juce::ResizableWindow& w, const juce::String& logLabel)
    {
        const FitResult r = fitForWindow(w, w.getScreenBounds());
        applyFitToWindow(w, r);
        if (r.largerThanWorkArea)
        {
            juce::Logger::writeToLog("[WindowFit] " + logLabel
                                     + " is larger than the screen work area and cannot be resized; title bar kept on screen");
        }
        return r;
    }
} // namespace window_screen_fit

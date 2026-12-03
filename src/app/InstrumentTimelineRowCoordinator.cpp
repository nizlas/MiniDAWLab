#include "app/InstrumentTimelineRowCoordinator.h"

#include "app/InstrumentRuntimeCoordinator.h"
#include "diagnostics/UiPaintLoadCounters.h"
#include "domain/Session.h"
#include "domain/SessionSnapshot.h"
#include "domain/Track.h"
#include "instruments/InstrumentTrackController.h"
#include "plugins/ExperimentalInstrumentHost.h"
#include "transport/Transport.h"
#include "ui/ForbiddenCursor.h"
#include "ui/InspectorView.h"
#include "ui/PlayheadPixelMapping.h"
#include "ui/TimelineClipEventChrome.h"
#include "ui/TimelineRulerView.h"
#include "ui/TimelineViewportModel.h"
#include "ui/TrackColourPalette.h"
#include "ui/TrackLanesView.h"
#include "ui/TrackRowHeightPresets.h"

#include <cmath>
#include <limits>
#include <tuple>
#include <unordered_map>
#include <optional>
#include <utility>
#include <vector>

namespace
{
/// Sample<->pixel mapping for the in-clip note preview; mirrors `getEventBoundsForClip`'s inputs so
/// note bars land in the same coordinate space as the clip rect. `sampleRate <= 0` disables preview.
struct MidiClipNotePreviewContext
{
    std::int64_t previewMoveDeltaSamples = 0;
    std::int64_t visibleStartSamples = 0;
    double samplesPerPixel = 0.0;
    float originX = 0.0f;
    double sampleRate = 0.0;
    /// Dirty-region cull window in lane-local px (zoom-freeze fix): note bars fully outside this
    /// window are skipped before any tick→sample math. Defaults cover everything (full repaint).
    float cullX0 = -1.0e12f;
    float cullX1 = 1.0e12f;
    /// Per-clip pitch range from the lane's cache (valid when min <= max); avoids rescanning all
    /// notes on every playhead-stripe repaint. Invalid → the preview scans and uses its own result.
    int cachedMinPitch = 128;
    int cachedMaxPitch = -1;
};

/// Full pitch scan over a clip's timeline notes (used to scale the preview rows). O(all notes) —
/// callers cache the result per clip and invalidate on controller change broadcasts.
[[nodiscard]] std::pair<int, int> scanClipNotePitchRange(const InstrumentMidiClip& clip) noexcept
{
    int minPitch = 128;
    int maxPitch = -1;
    for (const auto& n : clip.pattern.timelineNotes)
    {
        minPitch = juce::jmin(minPitch, n.midiNote);
        maxPitch = juce::jmax(maxPitch, n.midiNote);
    }
    return { minPitch, maxPitch };
}

/// Cubase-like note preview inside a MIDI clip rect (Slice 1, visual only): one bar per note,
/// x/width from note timing, y from pitch with **per-clip** min..max pitch scaling. Timeline notes
/// map through the shared timeline viewport; legacy step clips subdivide the locked clip length.
/// Drawing is clipped to `eb`; skipped for tiny rects or when no valid sample mapping exists
/// (permille fallback layout).
void paintMidiClipNotePreview(juce::Graphics& g,
                              const juce::Rectangle<float>& eb,
                              const InstrumentMidiClip& clip,
                              const MidiClipNotePreviewContext& ctx)
{
    constexpr float kMinNoteBarPx = 2.0f;
    constexpr float kVertPadPx = 3.0f;
    if (eb.getWidth() < 8.0f || ctx.samplesPerPixel <= 0.0 || !std::isfinite(ctx.samplesPerPixel)
        || ctx.sampleRate <= 0.0)
    {
        return;
    }
    const auto& timelineNotes = clip.pattern.timelineNotes;
    if (timelineNotes.empty())
    {
        return;
    }

    int minPitch = ctx.cachedMinPitch;
    int maxPitch = ctx.cachedMaxPitch;
    if (minPitch > maxPitch)
    {
        MINIDAW_UI_PAINT_ADD(midiLaneNoteIterations, timelineNotes.size());
        const auto range = scanClipNotePitchRange(clip);
        minPitch = range.first;
        maxPitch = range.second;
    }
    if (minPitch > maxPitch)
    {
        return;
    }
    if (minPitch == maxPitch)
    {
        // Single-pitch clip: widen the range so the one row reads as a centered band.
        minPitch = juce::jmax(0, minPitch - 2);
        maxPitch = juce::jmin(127, maxPitch + 2);
    }

    const juce::Rectangle<float> inner = eb.reduced(1.0f, kVertPadPx);
    if (inner.isEmpty())
    {
        return;
    }
    const int rows = maxPitch - minPitch + 1;
    const float rowH = inner.getHeight() / (float)rows;
    const float barH = juce::jlimit(1.5f, 7.0f, rowH * 0.8f);

    const juce::Graphics::ScopedSaveState save(g);
    g.reduceClipRegion(eb.toNearestInt());
    // Same colour family as the audio lane's waveform (lightblue on the shared clip body fill).
    g.setColour(juce::Colours::lightblue.withAlpha(0.75f));

    const auto drawNoteBar
        = [&](const std::int64_t absStart, const std::int64_t absEnd, const int pitch) noexcept {
              float x0 = TimelineRulerView::sessionSampleToLocalX(
                  absStart, ctx.originX, ctx.visibleStartSamples, ctx.samplesPerPixel);
              float x1 = TimelineRulerView::sessionSampleToLocalX(
                  absEnd, ctx.originX, ctx.visibleStartSamples, ctx.samplesPerPixel);
              if (x1 < x0)
              {
                  std::swap(x0, x1);
              }
              x1 = juce::jmax(x1, x0 + kMinNoteBarPx);
              if (x1 < eb.getX() || x0 > eb.getRight())
              {
                  return;
              }
              const float yCentre = inner.getBottom() - ((float)(pitch - minPitch) + 0.5f) * rowH;
              g.fillRect(x0, yCentre - barH * 0.5f, x1 - x0, barH);
          };

    const double bpm = clip.pattern.bpm > 0.0 ? clip.pattern.bpm : 120.0;
    const int tpq = experimentalEffectiveTicksPerQuarter(clip.pattern);
    const std::int64_t anchor = clip.timelineAnchorSamples + ctx.previewMoveDeltaSamples;

    // Dirty-region note cull (zoom-freeze fix): convert the dirty px window once to a tick window
    // relative to the clip anchor, then reject notes with two integer-ish compares before any
    // tick→sample math. `ticksToSignedSamples` is linear (samples = ticks * 60*sr/(bpm*tpq)).
    // Padding covers the enforced minimum bar width plus antialiasing.
    const double samplesPerTick = (60.0 * ctx.sampleRate) / (bpm * (double)juce::jmax(1, tpq));
    double cullTickLo = -std::numeric_limits<double>::infinity();
    double cullTickHi = std::numeric_limits<double>::infinity();
    if (samplesPerTick > 0.0 && std::isfinite(samplesPerTick))
    {
        const double padSamples = (kMinNoteBarPx + 4.0) * ctx.samplesPerPixel;
        const double sLo = (double)ctx.visibleStartSamples
                           + ((double)ctx.cullX0 - (double)ctx.originX) * ctx.samplesPerPixel
                           - padSamples;
        const double sHi = (double)ctx.visibleStartSamples
                           + ((double)ctx.cullX1 - (double)ctx.originX) * ctx.samplesPerPixel
                           + padSamples;
        cullTickLo = (sLo - (double)anchor) / samplesPerTick;
        cullTickHi = (sHi - (double)anchor) / samplesPerTick;
    }

    for (const auto& n : timelineNotes)
    {
        if ((double)(n.startTick + n.durationTicks) < cullTickLo || (double)n.startTick > cullTickHi)
        {
            continue;
        }
        MINIDAW_UI_PAINT_ADD(midiLaneNoteIterations, 1);
        const std::int64_t s = anchor + ticksToSignedSamples(n.startTick, bpm, tpq, ctx.sampleRate);
        const std::int64_t d = juce::jmax(
            std::int64_t{ 1 }, ticksToSignedSamples(n.durationTicks, bpm, tpq, ctx.sampleRate));
        drawNoteBar(s, s + d, n.midiNote);
    }
}

/// MIDI runtime clip: same outer chrome sequence as placed audio clips (`ClipWaveformView`); label only inside.
/// Paint order: body fill -> note preview -> selection overlay -> label (border/text stay readable).
/// `detail` (from the lane height, `track_row_heights::laneEventDetailForHeightPx`) is painting
/// only: Bars = a thin field over the clip's real time extent, Content = the box with the note
/// preview but without the name label, Full = everything. `bodyFill` is the track colour's
/// event body.
void paintRuntimeMidiClipEventBlock(juce::Graphics& g,
                                    juce::Rectangle<float> eb,
                                    bool selected,
                                    const juce::String& clipName,
                                    const InstrumentMidiClip* clipForNotePreview,
                                    const MidiClipNotePreviewContext& notePreviewCtx,
                                    const track_row_heights::LaneEventDetail detail,
                                    const juce::Colour bodyFill)
{
    using namespace mini_daw::timeline_clip_chrome;
    if (detail == track_row_heights::LaneEventDetail::Bars)
    {
        const float barH = juce::jmin((float) track_row_heights::kLaneBarFieldHeightPx, eb.getHeight());
        const juce::Rectangle<float> bar(eb.getX(), eb.getCentreY() - barH * 0.5f, eb.getWidth(), barH);
        paintEventChromeBody(g, bar, bodyFill);
        if (selected)
        {
            paintEventChromeSelectionOverlay(g, bar);
        }
        return;
    }
    paintEventChromeBody(g, eb, bodyFill);
    if (clipForNotePreview != nullptr) // Content and Full: the notes, scaled + clipped to the box
    {
        paintMidiClipNotePreview(g, eb, *clipForNotePreview, notePreviewCtx);
    }
    if (selected)
    {
        paintEventChromeSelectionOverlay(g, eb);
    }
    if (detail == track_row_heights::LaneEventDetail::Full)
    {
        const juce::String label = clipName.trim().isNotEmpty() ? clipName.trim() : juce::String("MIDI");
        paintEventTopLeftNameLabel(g, eb, label);
    }
}
} // namespace

struct InstrumentTimelineRowCoordinator::MidiEventLane final : public juce::Component,
                                                                 private juce::ChangeListener
{
    friend class InstrumentTimelineRowCoordinator;

    static constexpr bool kLogInstrumentLane = false;
    static constexpr float kClipDragThresholdPx = 3.0f;
    static constexpr int kTrimLaneEdgeHitPx = 7;

    explicit MidiEventLane(InstrumentTimelineRowCoordinator& ownerIn,
                            InstrumentTrackController* ctl,
                            TrackId timelineInstrumentTrackId) noexcept
        : owner_(ownerIn)
        , boundCtl_(ctl)
        , laneTimelineTrackId_(timelineInstrumentTrackId)
    {
        setOpaque(false);
        setWantsKeyboardFocus(true);
        if (boundCtl_ != nullptr)
        {
            boundCtl_->addChangeListener(this);
        }
    }

    ~MidiEventLane() override
    {
        restoreNormalCursorAfterInvalidMidiDrop();
        if (boundCtl_ != nullptr)
        {
            boundCtl_->removeChangeListener(this);
            boundCtl_ = nullptr;
        }
    }

    [[nodiscard]] TrackId laneTimelineTrackId() const noexcept { return laneTimelineTrackId_; }

    void attachControllerIfStillValid(InstrumentTrackController* ctl) noexcept
    {
        if (ctl == boundCtl_)
        {
            return;
        }
        if (boundCtl_ != nullptr)
        {
            boundCtl_->removeChangeListener(this);
        }
        boundCtl_ = ctl;
        if (boundCtl_ != nullptr)
        {
            boundCtl_->addChangeListener(this);
        }
    }

    [[nodiscard]] InstrumentTrackController* fixedControllerNullable() const noexcept { return boundCtl_; }

    void setInvalidMidiDropCursor() noexcept
    {
        if (cursorOverriddenForInvalidMidiDrop_)
        {
            return;
        }
        setMouseCursor(getForbiddenNoDropMouseCursor());
        cursorOverriddenForInvalidMidiDrop_ = true;
    }

    void restoreNormalCursorAfterInvalidMidiDrop() noexcept
    {
        if (!cursorOverriddenForInvalidMidiDrop_)
        {
            return;
        }
        setMouseCursor(
            juce::MouseCursor(juce::MouseCursor::StandardCursorType::NormalCursor));
        cursorOverriddenForInvalidMidiDrop_ = false;
    }

private:
    void changeListenerCallback(juce::ChangeBroadcaster*) override
    {
        // Any controller-side change (note edits, clip add/remove/rename, imports) may alter note
        // pitch content — drop the preview pitch-range cache before the repaint repopulates it.
        notePitchRangeCache_.clear();
        owner_.repaintInstrumentTrackRow();
        owner_.refreshMidiEditorInstrumentUiIfOpen();
    }

    /// Cached per-clip note pitch range for the preview row scaling (min > max = clip has no
    /// notes). Keyed by clip id, guarded by note count, cleared on controller change broadcasts —
    /// so 60 Hz playhead-stripe repaints don't rescan every note of every clip.
    [[nodiscard]] std::pair<int, int> cachedNotePitchRangeForClip(const InstrumentMidiClip& clip)
    {
        const auto it = notePitchRangeCache_.find(clip.id);
        if (it != notePitchRangeCache_.end()
            && std::get<0>(it->second) == clip.pattern.timelineNotes.size())
        {
            return { std::get<1>(it->second), std::get<2>(it->second) };
        }
        MINIDAW_UI_PAINT_ADD(midiLaneNoteIterations, clip.pattern.timelineNotes.size());
        const auto range = scanClipNotePitchRange(clip);
        notePitchRangeCache_[clip.id]
            = std::make_tuple(clip.pattern.timelineNotes.size(), range.first, range.second);
        return range;
    }

    // Note: this lane used to run a 20 Hz timer that repainted the whole lane while the transport
    // was playing. The lane's own content is static during playback (clip changes arrive via the
    // controller change listener), but each full-lane repaint forced the transparent
    // `PlayheadOverlay` above to redraw its line segment over this lane on a different cadence than
    // the rest of the line — the intermittent lead/lag over MIDI tracks. Removed; the overlay owns
    // all playhead drawing.

    void paint(juce::Graphics& g) override
    {
        MINIDAW_UI_PAINT_COUNT(midiLanePaints);
        using namespace mini_daw::timeline_clip_chrome;

        const auto laneContent = getLaneContentBounds();
        if (laneContent.isEmpty())
        {
            return;
        }

        // Dirty-region cull window (zoom-freeze fix): playhead stripe underpaints hit this lane
        // ~60×/s during playback with a clip region a few px wide; clips and notes fully outside
        // it are skipped. Full repaints pass the whole lane and paint everything as before.
        const juce::Rectangle<float> dirtyPx = g.getClipBounds().toFloat().expanded(2.0f, 0.0f);

        if (!crossTrackDropGhostSpans_.empty())
        {
            constexpr float kGhostCorner = mini_daw::timeline_clip_chrome::kEventCorner;
            for (const auto& span : crossTrackDropGhostSpans_)
            {
                const auto eb = getEventBoundsForSessionSpan(span.first, span.second, laneContent);
                if (eb.isEmpty())
                {
                    continue;
                }
                const juce::Rectangle<float> ghostRect = eb.toFloat();
                g.setColour(juce::Colour(0xff5a7a9a).withAlpha(0.28f));
                g.fillRoundedRectangle(ghostRect, kGhostCorner);
                g.setColour(juce::Colour(0xffa0b8d8).withAlpha(0.5f));
                g.drawRoundedRectangle(ghostRect, kGhostCorner, 1.0f);
            }
        }

        InstrumentTrackController* const ac = activeControllerNullable();
        if (ac == nullptr)
        {
            paintLiveTakePreview(g, laneContent);
            return;
        }

        // Shared per-paint mapping for the in-clip note preview; matches `getEventBoundsForClip`
        // (same viewport, same origin x — the vertical event margin does not shift x).
        MidiClipNotePreviewContext noteCtx;
        noteCtx.visibleStartSamples = owner_.timelineViewport_.getVisibleStartSamples();
        noteCtx.samplesPerPixel = owner_.timelineViewport_.getSamplesPerPixel();
        noteCtx.originX = (float)laneContent.getX();
        noteCtx.sampleRate = ac->getTimelineSampleRate();
        // Detail level from the lane height (Micro = bars, Mini = notes without label, Small+ =
        // full) and the track colour's event body — both painting-only; hit geometry is unchanged.
        const auto detail = track_row_heights::laneEventDetailForHeightPx(getHeight());
        const juce::Colour bodyFill
            = track_colour_palette::eventBodyFill(owner_.session_.getTrackColour(laneTimelineTrackId_));

        for (const auto& up : ac->getClips())
        {
            const auto* c = up.get();
            if (c == nullptr)
            {
                continue;
            }
            const bool sel = ac->isClipSelected(c->id);
            const std::int64_t previewDelta
                = (dragDragging_ && sel) ? dragEffectivePreviewDeltaSamples_ : std::int64_t{ 0 };
            std::optional<std::int64_t> trimStart;
            std::optional<std::int64_t> trimLen;
            if (trimLaneGestureActive_ && trimLaneClipId_ == c->id)
            {
                trimStart = trimLanePreviewStartSamples_;
                trimLen = trimLanePreviewLengthSamples_;
            }
            const auto eb = getEventBoundsForClip(*c, laneContent, previewDelta, trimStart, trimLen);
            if (eb.isEmpty())
            {
                continue;
            }
            if (!eb.toFloat().intersects(dirtyPx))
            {
                continue;
            }
            if (kLogInstrumentLane)
            {
                juce::Logger::writeToLog(
                    "instrument-lane: paint clip id=" + juce::String((juce::int64)c->id)
                    + " selected=" + juce::String(sel ? "true" : "false") + " eventBounds=" + eb.toString());
            }

            noteCtx.previewMoveDeltaSamples = previewDelta;
            noteCtx.cullX0 = dirtyPx.getX();
            noteCtx.cullX1 = dirtyPx.getRight();
            const auto pitchRange = cachedNotePitchRangeForClip(*c);
            noteCtx.cachedMinPitch = pitchRange.first;
            noteCtx.cachedMaxPitch = pitchRange.second;
            paintRuntimeMidiClipEventBlock(g, eb.toFloat(), sel, c->name, c, noteCtx, detail, bodyFill);

            const bool hideTrimCues = trimLaneGestureActive_ && trimLaneClipId_ == c->id;
            const bool onEventBodyTrimCue = hoverEventTrimCueId_ == c->id
                                            && !hoverLeftTrimHandleId_.has_value()
                                            && !hoverRightTrimHandleId_.has_value();
            const bool showLeftTrimHoverCue
                = !hideTrimCues && (hoverLeftTrimHandleId_ == c->id || onEventBodyTrimCue);
            const bool showRightTrimHoverCue
                = !hideTrimCues && (hoverRightTrimHandleId_ == c->id || onEventBodyTrimCue);
            if (showLeftTrimHoverCue)
            {
                paintEventChromeTrimHandle(g, eb.toFloat(), true);
            }
            if (showRightTrimHoverCue)
            {
                paintEventChromeTrimHandle(g, eb.toFloat(), false);
            }
        }

        // The running take is drawn ON TOP of the existing clips (like the audio lanes' take
        // preview over older material) — it is a preview only, never a playback source.
        paintLiveTakePreview(g, laneContent);
    }

    /// Exact time geometry of the running take on this lane (lane-local x), or nullopt.
    struct LiveTakePreviewGeometry
    {
        float xPassStart = 0.0f; ///< current pass start (record boundary / left locator after a wrap)
        float xHead = 0.0f;      ///< the playhead's display position — same value + transform as the line
        bool hasCompleted = false;
        float xCompleted0 = 0.0f;
        float xCompleted1 = 0.0f;
    };

    [[nodiscard]] std::optional<LiveTakePreviewGeometry> liveTakePreviewGeometry(const juce::Rectangle<int> laneContent) const
    {
        if (owner_.callbacks_.liveMidiTakePreviewForTrack == nullptr || laneContent.isEmpty())
        {
            return std::nullopt;
        }
        const auto preview = owner_.callbacks_.liveMidiTakePreviewForTrack(laneTimelineTrackId_);
        if (!preview.active)
        {
            return std::nullopt;
        }
        TimelineViewportModel& vp = owner_.timelineViewport_;
        const double spp = vp.getSamplesPerPixel();
        if (!(spp > 0.0) || !std::isfinite(spp))
        {
            return std::nullopt;
        }
        const std::int64_t visStart = vp.getVisibleStartSamples();
        const float originX = (float)laneContent.getX();
        // Right edge: the overlay's stored frame position (never re-sampled here), so the edge
        // and the playhead line share one column; the published transport position is only the
        // fallback when no overlay drives frames (tests / headless).
        const double headSamples = owner_.callbacks_.playheadDisplaySamplesForUi != nullptr
                                       ? owner_.callbacks_.playheadDisplaySamplesForUi()
                                       : (double)owner_.transport_.readPlayheadSamplesForUi();
        LiveTakePreviewGeometry geo;
        geo.xPassStart = TimelineRulerView::sessionSampleToLocalX(
            juce::jmax(std::int64_t{ 0 }, preview.currentPassStartSample), originX, visStart, spp);
        geo.xHead = playhead_pixel::localXForSample(headSamples, originX, visStart, spp);
        geo.hasCompleted = preview.completedEndExclusive > preview.completedStart;
        if (geo.hasCompleted)
        {
            geo.xCompleted0 = TimelineRulerView::sessionSampleToLocalX(
                juce::jmax(std::int64_t{ 0 }, preview.completedStart), originX, visStart, spp);
            geo.xCompleted1 = TimelineRulerView::sessionSampleToLocalX(
                juce::jmax(std::int64_t{ 0 }, preview.completedEndExclusive), originX, visStart, spp);
        }
        return geo;
    }

    /// Live MIDI take in progress on this row: a translucent red region from the CURRENT pass
    /// start to the playhead's display position — exact time geometry, no minimum width, no
    /// symmetric expansion (the 1.1.10 preview reused the clip-chrome helper, whose 40 px floor
    /// made the region start before the boundary and run ahead of the playhead). Earlier passes
    /// of this run are a dimmer wash. A very short region shows only a 2 px start marker; the
    /// "REC" label appears once it fits inside the region. Nothing is clickable here.
    void paintLiveTakePreview(juce::Graphics& g, const juce::Rectangle<int> laneContent) const
    {
        const auto geoOpt = liveTakePreviewGeometry(laneContent);
        if (!geoOpt.has_value())
        {
            return;
        }
        const LiveTakePreviewGeometry& geo = *geoOpt;
        using namespace mini_daw::timeline_clip_chrome;
        const juce::Rectangle<float> band = laneContent.toFloat().reduced(0.0f, kEventVerticalMargin);
        const auto clampX = [&band](const float x) { return juce::jlimit(band.getX(), band.getRight(), x); };

        if (geo.hasCompleted)
        {
            const float c0 = clampX(geo.xCompleted0);
            const float c1 = clampX(geo.xCompleted1);
            if (c1 - c0 >= 1.0f)
            {
                g.setColour(juce::Colour(0xffd01818).withAlpha(0.14f));
                g.fillRect(juce::Rectangle<float>(c0, band.getY(), c1 - c0, band.getHeight()));
            }
        }

        const float x0 = clampX(geo.xPassStart);
        const float x1 = clampX(geo.xHead);
        if (geo.xHead > geo.xPassStart && x1 - x0 >= 1.0f)
        {
            const juce::Rectangle<float> r(x0, band.getY(), x1 - x0, band.getHeight());
            g.setColour(juce::Colour(0xffd01818).withAlpha(0.28f));
            g.fillRect(r);
            g.setColour(juce::Colour(0xffff6060).withAlpha(0.7f));
            g.drawRect(r, 1.0f);
            constexpr float kLabelMinWidth = 34.0f;
            if (r.getWidth() >= kLabelMinWidth)
            {
                g.setColour(juce::Colours::white.withAlpha(0.85f));
                g.setFont(11.0f);
                g.drawText("REC", r.reduced(4.0f, 0.0f), juce::Justification::centredLeft, false);
            }
        }
        // Start marker: always at the real pass start while it is on screen (also covers the
        // frames right after a wrap, before the display position has advanced past the locator).
        if (geo.xPassStart >= band.getX() && geo.xPassStart <= band.getRight())
        {
            g.setColour(juce::Colour(0xffff6060).withAlpha(0.9f));
            g.fillRect(juce::Rectangle<float>(geo.xPassStart, band.getY(), 2.0f, band.getHeight()));
        }
    }

    /// Per-frame growth invalidation (see `InstrumentTimelineRowCoordinator::repaintLiveTakePreviewGrowth`).
    void repaintLiveTakePreviewGrowthForFrame()
    {
        const auto laneContent = getLaneContentBounds();
        const auto geoOpt = liveTakePreviewGeometry(laneContent);
        if (!geoOpt.has_value())
        {
            lastPreviewHeadX_ = std::numeric_limits<float>::quiet_NaN();
            return;
        }
        const float x = geoOpt->xHead;
        if (!std::isfinite(lastPreviewHeadX_))
        {
            lastPreviewHeadX_ = x;
            repaint();
            return;
        }
        if ((int)std::floor(lastPreviewHeadX_) == (int)std::floor(x))
        {
            return;
        }
        const int a = (int)std::floor(juce::jmin(lastPreviewHeadX_, x)) - 2;
        const int b = (int)std::ceil(juce::jmax(lastPreviewHeadX_, x)) + 2;
        lastPreviewHeadX_ = x;
        repaint(juce::Rectangle<int>(a, 0, juce::jmax(1, b - a), getHeight()));
    }

    [[nodiscard]] std::optional<std::pair<int, int>> liveTakePreviewPixelSpan() const
    {
        const auto geoOpt = liveTakePreviewGeometry(getLaneContentBounds());
        if (!geoOpt.has_value())
        {
            return std::nullopt;
        }
        return std::make_pair(juce::roundToInt(geoOpt->xPassStart), juce::roundToInt(geoOpt->xHead));
    }

    float lastPreviewHeadX_ = std::numeric_limits<float>::quiet_NaN();

    void mouseDown(const juce::MouseEvent& e) override
    {
        if (e.mods.isMiddleButtonDown())
        {
            // Middle button = TrackLanesView hand-pan; never select/edit MIDI clips.
            return;
        }
        // Any new press invalidates a pending delayed rename open (fast double clicks never rename).
        ++renameArmGeneration_;
        mouseDownOnSelectedClipNameLabel_ = false;
        renameArmedClipId_ = 0;
        hoverEventTrimCueId_.reset();
        hoverLeftTrimHandleId_.reset();
        hoverRightTrimHandleId_.reset();

        const auto pos = e.getPosition();
        if (kLogInstrumentLane)
        {
            juce::Logger::writeToLog("instrument-lane: mouseDown x=" + juce::String(pos.x) + " y="
                                     + juce::String(pos.y));
        }

        if (!getLocalBounds().contains(pos))
        {
            return;
        }

        InstrumentTrackController* const ac = activeControllerNullable();
        if (ac == nullptr)
        {
            return;
        }

        dragCouldMove_ = false;
        dragDragging_ = false;
        dragEffectivePreviewDeltaSamples_ = 0;
        trimLaneGestureActive_ = false;
        trimLaneDragging_ = false;
        if (arrangementGestureOwned_)
        {
            if (auto* stuck = dynamic_cast<TrackLanesView*>(getParentComponent()))
            {
                stuck->cancelArrangementGesture();
            }
            arrangementGestureOwned_ = false;
            arrangementGestureClipId_ = 0;
            arrangementGestureClipStart_ = 0;
        }
        owner_.clearInstrumentMidiCrossTrackDropGhosts();
        restoreNormalCursorAfterInvalidMidiDrop();

        const bool midiMoveBlocked = owner_.trackLanes_.isInstrumentMidiClipMoveBlocked();
        const auto laneContent = getLaneContentBounds();

        if (e.mods.isPopupMenu())
        {
            if (auto* clip = hitTestClipAtEvent(e.position))
            {
                // Right-click on a MIDI event: a selection that already contains it is kept (so a
                // multi-selection can be merged); otherwise it becomes the only selection. Then
                // the arrangement event menu. Never starts a move, trim or split.
                if (!ac->isClipSelected(clip->id))
                {
                    if (owner_.callbacks_.clearAudioAndOtherInstrumentSelectionsForMidiTrack != nullptr)
                    {
                        owner_.callbacks_.clearAudioAndOtherInstrumentSelectionsForMidiTrack(laneTimelineTrackId_);
                    }
                    ac->setSelectedClipIdsExclusive(clip->id);
                }
                repaint();
                if (auto* lanes = dynamic_cast<TrackLanesView*>(getParentComponent()))
                {
                    lanes->requestArrangementEventContextMenu();
                }
                return;
            }
        }

        if (auto* lanesForTool = dynamic_cast<TrackLanesView*>(getParentComponent());
            lanesForTool != nullptr && lanesForTool->activeEditTool() == EditTool::Split)
        {
            if (auto* clip = hitTestClipAtEvent(e.position))
            {
                std::int64_t splitT = snapTimelineSample(laneTimelineSampleAtLocalX(e.position.toInt()));
                const std::int64_t windowStart = clip->startSamples;
                const std::int64_t windowEnd = windowStart + clip->lengthSamples;
                if (splitT <= windowStart)
                {
                    splitT = windowStart + 1;
                }
                if (splitT >= windowEnd)
                {
                    splitT = windowEnd - 1;
                }
                if (splitT > windowStart && splitT < windowEnd)
                {
                    const InstrumentMidiClipId id = clip->id;
                    const TrackId laneTid = laneTimelineTrackId_;
                    if (auto execute = owner_.callbacks_.executeUndoableInstrumentEdit)
                    {
                        execute(juce::String("Split MIDI clip"), [this, laneTid, id, splitT]() -> bool {
                            InstrumentTrackController* ctl
                                = owner_.instrumentRuntime_.getMidiClipControllerForTrack(laneTid);
                            if (ctl == nullptr || !ctl->hasInstrumentTrack())
                            {
                                return false;
                            }
                            const bool ok = ctl->splitInstrumentMidiClip(id, splitT);
                            if (ok)
                            {
                                owner_.trackLanes_.repaint();
                                owner_.inspector_.refreshFromSession();
                            }
                            return ok;
                        });
                    }
                    else
                    {
                        (void)ac->splitInstrumentMidiClip(id, splitT);
                        owner_.trackLanes_.repaint();
                        owner_.inspector_.refreshFromSession();
                    }
                }
            }
            return;
        }

        if (!midiMoveBlocked && timelineMappingAvailableForClipDrag_() && !laneContent.isEmpty())
        {
            // Iterate front-to-back paint order is oldest-first; hits must prefer the topmost clip (last in
            // z-order), otherwise another clip's minimum-width hit rect can steal edges from a newer paste.
            const auto& clips = ac->getClips();
            for (auto it = clips.rbegin(); it != clips.rend(); ++it)
            {
                InstrumentMidiClip* const c = it->get();
                if (c == nullptr)
                {
                    continue;
                }
                const auto eb = getEventBoundsForClip(*c, laneContent, 0);
                if (eb.isEmpty() || !eb.contains(pos.toInt()))
                {
                    continue;
                }
                const int px = pos.x;
                const bool leftZone = px <= eb.getX() + kTrimLaneEdgeHitPx;
                const bool rightZone = px >= eb.getRight() - kTrimLaneEdgeHitPx;
                if (!leftZone && !rightZone)
                {
                    continue;
                }

                trimLaneGestureActive_ = true;
                trimLaneLeftEdge_ = leftZone;
                trimLaneClipId_ = c->id;
                trimLaneInitialStartSamples_ = c->startSamples;
                trimLaneInitialLengthSamples_ = c->lengthSamples;
                trimLanePreviewStartSamples_ = c->startSamples;
                trimLanePreviewLengthSamples_ = c->lengthSamples;
                trimLanePublishedDuringDrag_ = false;
                trimLaneUndoBefore_.clear();
                if (owner_.callbacks_.captureInstrumentMusicalUndoSnapshot)
                {
                    trimLaneUndoBefore_ = owner_.callbacks_.captureInstrumentMusicalUndoSnapshot();
                }

                const bool toggleMultiTrim = e.mods.isCommandDown() || e.mods.isCtrlDown();
                const bool addMultiTrim = e.mods.isShiftDown() && !toggleMultiTrim;
                if (toggleMultiTrim)
                {
                    ac->toggleClipSelection(c->id);
                    if (!ac->isClipSelected(c->id))
                    {
                        trimLaneGestureActive_ = false;
                        repaint();
                        return;
                    }
                    ac->setActiveSelectedClipId(c->id);
                }
                else if (addMultiTrim)
                {
                    ac->addClipToSelection(c->id);
                    ac->setActiveSelectedClipId(c->id);
                }
                else
                {
                    if (owner_.callbacks_.clearAudioAndOtherInstrumentSelectionsForMidiTrack != nullptr)
                    {
                        owner_.callbacks_.clearAudioAndOtherInstrumentSelectionsForMidiTrack(laneTimelineTrackId_);
                    }
                    if (ac->isClipSelected(c->id))
                    {
                        ac->setActiveSelectedClipId(c->id);
                    }
                    else
                    {
                        ac->setSelectedClipIdsExclusive(c->id);
                    }
                }

                repaint();
                return;
            }
        }

        if (auto* clip = hitTestClipAtEvent(e.position))
        {
            const bool toggleMulti = e.mods.isCommandDown() || e.mods.isCtrlDown();
            const bool addMulti = e.mods.isShiftDown() && !toggleMulti;
            if (toggleMulti || addMulti)
            {
                if (toggleMulti)
                {
                    ac->toggleClipSelection(clip->id);
                }
                else
                {
                    ac->addClipToSelection(clip->id);
                }
                if (ac->isClipSelected(clip->id))
                {
                    ac->setActiveSelectedClipId(clip->id);
                }
                repaint();
                return;
            }
            else
            {
                auto* lanes = dynamic_cast<TrackLanesView*>(getParentComponent());
                const bool keepGroup = ac->isClipSelected(clip->id) && lanes != nullptr
                                       && lanes->arrangementSelectedEventCount() > 1;
                if (!keepGroup
                    && owner_.callbacks_.clearAudioAndOtherInstrumentSelectionsForMidiTrack != nullptr)
                {
                    owner_.callbacks_.clearAudioAndOtherInstrumentSelectionsForMidiTrack(laneTimelineTrackId_);
                }
                if (ac->isClipSelected(clip->id))
                {
                    // Plain click on an already-selected clip: activate only (preserves multi-selection,
                    // including for double-click's first click).
                    ac->setActiveSelectedClipId(clip->id);
                    // Explorer-style rename arm: single click on the name label of the selected clip.
                    if (e.getNumberOfClicks() == 1)
                    {
                        const auto nameR = mini_daw::timeline_clip_chrome::clipEventTopLeftNameBounds(
                            getEventBoundsForClip(*clip, getLaneContentBounds(), 0).toFloat());
                        if (!nameR.isEmpty() && nameR.contains(e.position))
                        {
                            mouseDownOnSelectedClipNameLabel_ = true;
                            renameArmedClipId_ = clip->id;
                        }
                    }
                    if (keepGroup
                        && lanes->beginArrangementGroupDrag(
                            ArrangementEventId{ ArrangementEventKind::MidiClip, laneTimelineTrackId_, clip->id },
                            e.getEventRelativeTo(lanes).getPosition()))
                    {
                        arrangementGestureOwned_ = true;
                        arrangementGestureClipId_ = clip->id;
                        arrangementGestureClipStart_ = clip->startSamples;
                        dragMouseDownLocal_ = e.position.toInt();
                        dragMouseDownScreen_ = e.getScreenPosition().toFloat();
                        dragCouldMove_ = false;
                        grabKeyboardFocus();
                        repaint();
                        return;
                    }
                }
                else
                {
                    ac->setSelectedClipIdsExclusive(clip->id);
                }
            }
            if (kLogInstrumentLane)
            {
                juce::Logger::writeToLog(
                    "instrument-lane: hit clip id=" + juce::String((juce::int64)clip->id) + " selected=true");
            }

            dragMouseDownLocal_ = e.position.toInt();
            dragMouseDownScreen_ = e.getScreenPosition().toFloat();
            if (auto* lanes = dynamic_cast<TrackLanesView*>(getParentComponent());
                lanes != nullptr && ac->isClipSelected(clip->id) && lanes->arrangementSelectedEventCount() > 1
                && lanes->beginArrangementGroupDrag(
                    ArrangementEventId{ ArrangementEventKind::MidiClip, laneTimelineTrackId_, clip->id },
                    e.getEventRelativeTo(lanes).getPosition()))
            {
                arrangementGestureOwned_ = true;
                arrangementGestureClipId_ = clip->id;
                arrangementGestureClipStart_ = clip->startSamples;
                dragCouldMove_ = false;
                grabKeyboardFocus();
                repaint();
                return;
            }
            dragCouldMove_ = !midiMoveBlocked && ac->isClipSelected(clip->id)
                             && timelineMappingAvailableForClipDrag_();
        }
        else
        {
            if (auto* lanes = dynamic_cast<TrackLanesView*>(getParentComponent());
                lanes != nullptr
                && lanes->armArrangementMarquee(e.getEventRelativeTo(lanes).getPosition(), e.mods.isShiftDown()))
            {
                arrangementGestureOwned_ = true;
                grabKeyboardFocus();
                repaint();
                return;
            }
            if (owner_.callbacks_.clearAllArrangementEventSelections != nullptr)
            {
                owner_.callbacks_.clearAllArrangementEventSelections();
            }
            else
            {
                ac->clearClipSelection();
            }
            if (kLogInstrumentLane)
            {
                juce::Logger::writeToLog("instrument-lane: no hit");
            }
        }

        repaint();
    }

    void mouseDrag(const juce::MouseEvent& e) override
    {
        if (e.mods.isMiddleButtonDown())
        {
            return;
        }
        if (arrangementGestureOwned_)
        {
            if (auto* lanes = dynamic_cast<TrackLanesView*>(getParentComponent()))
            {
                std::optional<std::int64_t> proposed;
                if (arrangementGestureClipId_ != 0)
                {
                    const std::int64_t s0 = laneTimelineSampleAtLocalX(dragMouseDownLocal_);
                    const std::int64_t s1 = laneTimelineSampleAtLocalX(e.position.toInt());
                    proposed = arrangementGestureClipStart_ + (s1 - s0);
                }
                const bool dropOk = lanes->updateArrangementGesture(
                    e.getEventRelativeTo(lanes).getPosition(), proposed);
                if (dropOk)
                {
                    restoreNormalCursorAfterInvalidMidiDrop();
                }
                else
                {
                    setInvalidMidiDropCursor();
                }
            }
            return;
        }
        if (trimLaneGestureActive_)
        {
            owner_.clearInstrumentMidiCrossTrackDropGhosts();
            restoreNormalCursorAfterInvalidMidiDrop();
            if (owner_.trackLanes_.isInstrumentMidiClipMoveBlocked())
            {
                return;
            }
            constexpr std::int64_t kMinLen = 1;
            const std::int64_t sPtr = laneTimelineSampleAtLocalX(e.position.toInt());
            const std::int64_t initEndEx = trimLaneInitialStartSamples_ + trimLaneInitialLengthSamples_;
            if (trimLaneLeftEdge_)
            {
                std::int64_t ns = juce::jmin(sPtr, initEndEx - kMinLen);
                ns = juce::jmax(std::int64_t{ 0 }, ns);
                ns = snapTimelineSample(ns);
                ns = juce::jmin(ns, initEndEx - kMinLen);
                ns = juce::jmax(std::int64_t{ 0 }, ns);
                trimLanePreviewStartSamples_ = ns;
                trimLanePreviewLengthSamples_ = initEndEx - ns;
            }
            else
            {
                std::int64_t ne = juce::jmax(sPtr, trimLaneInitialStartSamples_ + kMinLen);
                ne = snapTimelineSample(ne);
                ne = juce::jmax(ne, trimLaneInitialStartSamples_ + kMinLen);
                trimLanePreviewStartSamples_ = trimLaneInitialStartSamples_;
                trimLanePreviewLengthSamples_ = ne - trimLaneInitialStartSamples_;
            }
            trimLaneDragging_ = true;
            if (InstrumentTrackController* const live = activeControllerNullable();
                live != nullptr && !owner_.trackLanes_.isInstrumentMidiClipMoveBlocked())
            {
                // The picture and the sounding window move together. Undo is one step at mouse-up.
                if (live->applyInstrumentMidiClipVisibleTrim(trimLaneClipId_,
                                                             trimLanePreviewStartSamples_,
                                                             trimLanePreviewLengthSamples_))
                {
                    trimLanePublishedDuringDrag_ = true;
                }
            }
            repaint();
            return;
        }

        if (!dragCouldMove_)
        {
            return;
        }

        InstrumentTrackController* const ac = activeControllerNullable();
        if (ac == nullptr || owner_.trackLanes_.isInstrumentMidiClipMoveBlocked())
        {
            owner_.clearInstrumentMidiCrossTrackDropGhosts();
            restoreNormalCursorAfterInvalidMidiDrop();
            return;
        }

        const std::int64_t s0 = laneTimelineSampleAtLocalX(dragMouseDownLocal_);
        const std::int64_t s1 = laneTimelineSampleAtLocalX(e.position.toInt());
        const std::int64_t rawDelta = s1 - s0;
        std::int64_t effDelta = ac->clampInstrumentMidiClipMoveDeltaForCurrentSelection(rawDelta);
        const std::int64_t minSelStart = earliestSelectedClipStartSamples(*ac);
        if (minSelStart != std::numeric_limits<std::int64_t>::max())
        {
            const std::int64_t targetEarliest = minSelStart + effDelta;
            const std::int64_t snappedEarliest = snapTimelineSample(targetEarliest);
            effDelta = snappedEarliest - minSelStart;
            effDelta = ac->clampInstrumentMidiClipMoveDeltaForCurrentSelection(effDelta);
        }

        if (!dragDragging_)
        {
            if (e.getDistanceFromDragStart() < kClipDragThresholdPx)
            {
                owner_.clearInstrumentMidiCrossTrackDropGhosts();
                restoreNormalCursorAfterInvalidMidiDrop();
                return;
            }
            dragDragging_ = true;
        }

        dragEffectivePreviewDeltaSamples_ = effDelta;

        std::optional<TrackId> hoverDest
            = owner_.instrumentMidiLaneHitAtScreen(e.getScreenPosition().toFloat());
        if (!hoverDest.has_value() && getLocalBounds().contains(e.getPosition()))
        {
            hoverDest = laneTimelineTrackId_;
        }
        std::vector<std::pair<std::int64_t, std::int64_t>> ghostSpans;
        if (hoverDest.has_value() && *hoverDest != laneTimelineTrackId_)
        {
            ghostSpans.reserve(ac->getSelectedClipIds().size());
            for (const InstrumentMidiClipId cid : ac->getSelectedClipIds())
            {
                const InstrumentMidiClip* const c = ac->getClipById(cid);
                if (c == nullptr || c->lengthSamples <= 0)
                {
                    continue;
                }
                ghostSpans.emplace_back(c->startSamples + effDelta, c->lengthSamples);
            }
        }
        owner_.syncInstrumentMidiCrossTrackDropGhostPreview(laneTimelineTrackId_, hoverDest, std::move(ghostSpans));

        if (hoverDest.has_value())
        {
            restoreNormalCursorAfterInvalidMidiDrop();
        }
        else
        {
            setInvalidMidiDropCursor();
        }

        repaint();
        if (auto* parent = getParentComponent())
        {
            parent->repaint(getBoundsInParent());
        }
        owner_.repaintInstrumentTrackRow();
    }

    bool keyPressed(const juce::KeyPress& key) override
    {
        if (key == juce::KeyPress::escapeKey && arrangementGestureOwned_)
        {
            if (auto* lanes = dynamic_cast<TrackLanesView*>(getParentComponent()))
            {
                lanes->cancelArrangementGesture();
            }
            arrangementGestureOwned_ = false;
            arrangementGestureClipId_ = 0;
            return true;
        }
        return false;
    }

    void mouseUp(const juce::MouseEvent& e) override
    {
        if (e.mods.isMiddleButtonDown())
        {
            return;
        }
        if (arrangementGestureOwned_)
        {
            arrangementGestureOwned_ = false;
            bool dragged = false;
            if (auto* lanes = dynamic_cast<TrackLanesView*>(getParentComponent()))
            {
                dragged = lanes->endArrangementGesture();
            }
            owner_.clearInstrumentMidiCrossTrackDropGhosts();
            restoreNormalCursorAfterInvalidMidiDrop();
            if (!dragged && mouseDownOnSelectedClipNameLabel_ && renameArmedClipId_ != 0
                && e.getNumberOfClicks() == 1)
            {
                const InstrumentMidiClipId cid = renameArmedClipId_;
                const int gen = renameArmGeneration_;
                juce::Component::SafePointer<MidiEventLane> safe(this);
                juce::Timer::callAfterDelay(
                    mini_daw::timeline_clip_chrome::kClipRenameSecondClickDelayMs, [safe, gen, cid] {
                        if (safe != nullptr && gen == safe->renameArmGeneration_)
                        {
                            safe->beginInlineClipRename(cid);
                        }
                    });
            }
            mouseDownOnSelectedClipNameLabel_ = false;
            renameArmedClipId_ = 0;
            arrangementGestureClipId_ = 0;
            dragCouldMove_ = false;
            dragDragging_ = false;
            repaint();
            return;
        }
        owner_.clearInstrumentMidiCrossTrackDropGhosts();
        restoreNormalCursorAfterInvalidMidiDrop();
        InstrumentTrackController* const ac = activeControllerNullable();

        if (trimLaneGestureActive_)
        {
            const bool changed = trimLanePreviewStartSamples_ != trimLaneInitialStartSamples_
                                 || trimLanePreviewLengthSamples_ != trimLaneInitialLengthSamples_;
            if (changed && ac != nullptr && !owner_.trackLanes_.isInstrumentMidiClipMoveBlocked())
            {
                const TrackId laneTid = laneTimelineTrackId_;
                const InstrumentMidiClipId cid = trimLaneClipId_;
                const std::int64_t ns = trimLanePreviewStartSamples_;
                const std::int64_t nl = trimLanePreviewLengthSamples_;
                if (trimLanePublishedDuringDrag_)
                {
                    (void)ac->applyInstrumentMidiClipVisibleTrim(cid, ns, nl);
                    if (owner_.callbacks_.recordAppliedInstrumentMusicalEdit
                        && !trimLaneUndoBefore_.empty())
                    {
                        owner_.callbacks_.recordAppliedInstrumentMusicalEdit(
                            juce::String("Trim MIDI clip"), std::move(trimLaneUndoBefore_));
                    }
                    owner_.trackLanes_.repaint();
                    owner_.inspector_.refreshFromSession();
                }
                else
                {
                    auto execute = owner_.callbacks_.executeUndoableInstrumentEdit;
                    if (execute != nullptr)
                    {
                        execute(juce::String("Trim MIDI clip"), [this, laneTid, cid, ns, nl]() mutable -> bool {
                            InstrumentRuntimeCoordinator& rc = owner_.instrumentRuntime_;
                            InstrumentTrackController* ctl = rc.getMidiClipControllerForTrack(laneTid);
                            if (ctl == nullptr || !ctl->hasInstrumentTrack())
                            {
                                return false;
                            }
                            const bool ok = ctl->applyInstrumentMidiClipVisibleTrim(cid, ns, nl);
                            if (ok)
                            {
                                owner_.trackLanes_.repaint();
                                owner_.inspector_.refreshFromSession();
                            }
                            return ok;
                        });
                    }
                    else if (ac->applyInstrumentMidiClipVisibleTrim(cid, ns, nl))
                    {
                        owner_.trackLanes_.repaint();
                        owner_.inspector_.refreshFromSession();
                    }
                }
            }
            trimLaneGestureActive_ = false;
            trimLaneDragging_ = false;
            trimLanePublishedDuringDrag_ = false;
            trimLaneUndoBefore_.clear();
        }

        const bool commitMove = ac != nullptr && !owner_.trackLanes_.isInstrumentMidiClipMoveBlocked()
                                 && dragCouldMove_
                                 && (dragDragging_ || e.getDistanceFromDragStart() >= kClipDragThresholdPx);
        std::int64_t dCommit = 0;
        std::optional<TrackId> dropLane;
        std::vector<InstrumentMidiClipId> clipIdsOrdered;
        if (commitMove)
        {
            const std::int64_t s0 = laneTimelineSampleAtLocalX(dragMouseDownLocal_);
            const std::int64_t s1 = laneTimelineSampleAtLocalX(e.position.toInt());
            dCommit = ac->clampInstrumentMidiClipMoveDeltaForCurrentSelection(s1 - s0);

            const std::int64_t minSelStart = earliestSelectedClipStartSamples(*ac);
            if (minSelStart != std::numeric_limits<std::int64_t>::max())
            {
                const std::int64_t targetEarliest = minSelStart + dCommit;
                const std::int64_t snappedEarliest = snapTimelineSample(targetEarliest);
                dCommit = snappedEarliest - minSelStart;
                dCommit = ac->clampInstrumentMidiClipMoveDeltaForCurrentSelection(dCommit);
            }

            dropLane = owner_.instrumentMidiLaneHitAtScreen(e.getScreenPosition().toFloat());
            if (!dropLane.has_value() && getLocalBounds().contains(e.getPosition()))
            {
                dropLane = laneTimelineTrackId_;
            }
            clipIdsOrdered = ac->getSelectedClipIds();
            // Drop the preview before the model moves. The change broadcast repaints synchronously,
            // and a preview still applied on top of the new start would draw the event twice as far.
            dragEffectivePreviewDeltaSamples_ = 0;
        }
        if (commitMove)
        {
            const TrackId destTid = dropLane.value_or(laneTimelineTrackId_);

            if (destTid != laneTimelineTrackId_)
            {
                auto execute = owner_.callbacks_.executeUndoableInstrumentEdit;
                if (execute != nullptr)
                {
                    const TrackId srcTid = laneTimelineTrackId_;
                    execute(
                        juce::String("Move MIDI clip"),
                        [this, srcTid, destTid, clipIdsOrdered, dCommit]() mutable -> bool {
                            if (clipIdsOrdered.empty())
                            {
                                return false;
                            }
                            InstrumentRuntimeCoordinator& rc = owner_.instrumentRuntime_;
                            const std::vector<InstrumentMidiClipId> beforeIds = clipIdsOrdered;
                            std::vector<InstrumentMidiClipId> ids = std::move(clipIdsOrdered);
                            std::vector<InstrumentMidiClipId> newIds;
                            const bool ok = rc.moveInstrumentMidiClipsBetweenTracks(
                                srcTid, destTid, std::move(ids), dCommit, false, &newIds);
                            if (ok)
                            {
                                if (owner_.noteArrangementSelection_)
                                {
                                    ArrangementSelectionUndoSides sides;
                                    for (const InstrumentMidiClipId id : beforeIds)
                                    {
                                        ArrangementEventSelectionRef ref;
                                        ref.kind = ArrangementEventSelectionKind::MidiClip;
                                        ref.trackId = srcTid;
                                        ref.eventId = id;
                                        sides.before.push_back(ref);
                                    }
                                    for (const InstrumentMidiClipId id : newIds)
                                    {
                                        ArrangementEventSelectionRef ref;
                                        ref.kind = ArrangementEventSelectionKind::MidiClip;
                                        ref.trackId = destTid;
                                        ref.eventId = id;
                                        sides.after.push_back(ref);
                                    }
                                    owner_.noteArrangementSelection_(std::move(sides));
                                }
                                if (owner_.callbacks_.clearAudioAndOtherInstrumentSelectionsForMidiTrack != nullptr)
                                {
                                    owner_.callbacks_.clearAudioAndOtherInstrumentSelectionsForMidiTrack(destTid);
                                }
                                owner_.trackLanes_.repaint();
                                owner_.inspector_.refreshFromSession();
                            }
                            return ok;
                        });
                }
                else
                {
                    std::vector<InstrumentMidiClipId> ids = clipIdsOrdered;
                    if (!ids.empty()
                        && owner_.instrumentRuntime_.moveInstrumentMidiClipsBetweenTracks(
                               laneTimelineTrackId_, destTid, std::move(ids), dCommit))
                    {
                        if (owner_.callbacks_.clearAudioAndOtherInstrumentSelectionsForMidiTrack != nullptr)
                        {
                            owner_.callbacks_.clearAudioAndOtherInstrumentSelectionsForMidiTrack(destTid);
                        }
                        owner_.trackLanes_.repaint();
                        owner_.inspector_.refreshFromSession();
                    }
                }
            }
            else if (dCommit != 0)
            {
                auto execute = owner_.callbacks_.executeUndoableInstrumentEdit;
                if (execute != nullptr)
                {
                    TrackId laneTid = laneTimelineTrackId_;
                    execute(juce::String("Move MIDI clip"), [this, laneTid, dCommit]() mutable -> bool {
                        InstrumentRuntimeCoordinator& rc = owner_.instrumentRuntime_;
                        InstrumentTrackController* ctl = rc.getMidiClipControllerForTrack(laneTid);
                        if (ctl == nullptr || !ctl->hasInstrumentTrack())
                        {
                            return false;
                        }
                        const std::vector<InstrumentMidiClipId> ids = ctl->getSelectedClipIds();
                        const bool ok = ctl->moveSelectedInstrumentMidiClipsByDeltaSamples(dCommit);
                        if (ok && owner_.noteArrangementSelection_)
                        {
                            ArrangementSelectionUndoSides sides;
                            for (const InstrumentMidiClipId id : ids)
                            {
                                ArrangementEventSelectionRef ref;
                                ref.kind = ArrangementEventSelectionKind::MidiClip;
                                ref.trackId = laneTid;
                                ref.eventId = id;
                                sides.before.push_back(ref);
                                sides.after.push_back(ref);
                            }
                            owner_.noteArrangementSelection_(std::move(sides));
                        }
                        if (ok)
                        {
                            owner_.trackLanes_.repaint();
                            owner_.inspector_.refreshFromSession();
                        }
                        return ok;
                    });
                }
                else
                {
                    if (ac->moveSelectedInstrumentMidiClipsByDeltaSamples(dCommit))
                    {
                        owner_.trackLanes_.repaint();
                        owner_.inspector_.refreshFromSession();
                    }
                }
            }
        }

        if (mouseDownOnSelectedClipNameLabel_ && renameArmedClipId_ != 0 && !dragDragging_
            && e.getDistanceFromDragStart() < kClipDragThresholdPx && e.getNumberOfClicks() == 1)
        {
            // Slow second click on the selected clip's name label: open the inline rename editor
            // after the double-click window (a newer press bumps the generation and cancels this,
            // so a fast double-click keeps opening the MIDI editor instead).
            const InstrumentMidiClipId cid = renameArmedClipId_;
            const int gen = renameArmGeneration_;
            juce::Component::SafePointer<MidiEventLane> safe(this);
            juce::Timer::callAfterDelay(
                mini_daw::timeline_clip_chrome::kClipRenameSecondClickDelayMs, [safe, gen, cid] {
                    if (safe != nullptr && gen == safe->renameArmGeneration_)
                    {
                        safe->beginInlineClipRename(cid);
                    }
                });
        }
        mouseDownOnSelectedClipNameLabel_ = false;
        renameArmedClipId_ = 0;
        dragCouldMove_ = false;
        dragDragging_ = false;
        dragEffectivePreviewDeltaSamples_ = 0;
        [[maybe_unused]] const bool hoverDirty = refreshMidiLaneTrimHoverAffordances(e.getPosition());
        repaint();
    }

    void beginInlineClipRename(const InstrumentMidiClipId clipId)
    {
        InstrumentTrackController* const ac = activeControllerNullable();
        if (ac == nullptr || clipId == 0 || dragDragging_ || trimLaneGestureActive_)
        {
            return;
        }
        const InstrumentMidiClip* clip = nullptr;
        for (const auto& up : ac->getClips())
        {
            if (up != nullptr && up->id == clipId)
            {
                clip = up.get();
                break;
            }
        }
        if (clip == nullptr)
        {
            return;
        }
        const auto laneContent = getLaneContentBounds();
        if (laneContent.isEmpty())
        {
            return;
        }
        const auto eb = getEventBoundsForClip(*clip, laneContent, 0);
        if (eb.isEmpty())
        {
            return;
        }
        dismissInlineClipRename(false);

        if (clipRenameEditor_ == nullptr)
        {
            clipRenameEditor_ = std::make_unique<juce::TextEditor>("midiClipRenameEdit");
            clipRenameEditor_->setMultiLine(false);
            clipRenameEditor_->setReturnKeyStartsNewLine(false);
            clipRenameEditor_->setFont(juce::Font(juce::FontOptions().withHeight(12.0f)));
            clipRenameEditor_->setSelectAllWhenFocused(true);
            clipRenameEditor_->onReturnKey = [this] { dismissInlineClipRename(true); };
            clipRenameEditor_->onEscapeKey = [this] { dismissInlineClipRename(false); };
            // Focus loss commits — same convention as track-header rename.
            clipRenameEditor_->onFocusLost = [this] { dismissInlineClipRename(true); };
            addChildComponent(*clipRenameEditor_);
        }

        renameEditingClipId_ = clipId;
        clipRenameEditor_->setText(clip->name.trim(), false);
        juce::Rectangle<int> box = mini_daw::timeline_clip_chrome::clipEventTopLeftNameBounds(
            eb.toFloat()).toNearestInt();
        box.setHeight(20);
        box.setWidth(juce::jmax(box.getWidth(), 96));
        box = box.constrainedWithin(getLocalBounds().reduced(1));
        clipRenameEditor_->setBounds(box);
        clipRenameEditor_->setVisible(true);
        clipRenameEditor_->toFront(false);
        clipRenameEditor_->grabKeyboardFocus();
        repaint();
    }

    void dismissInlineClipRename(const bool commit)
    {
        if (clipRenameEditor_ == nullptr || !clipRenameEditor_->isVisible() || renameDismissInProgress_)
        {
            return;
        }
        renameDismissInProgress_ = true;
        const InstrumentMidiClipId cid = renameEditingClipId_;
        const juce::String text = clipRenameEditor_->getText().trim();
        renameEditingClipId_ = 0;
        clipRenameEditor_->setVisible(false);

        // Empty text = cancel (keep the old name): the safest behavior for accidental clears.
        if (commit && cid != 0 && text.isNotEmpty())
        {
            auto execute = owner_.callbacks_.executeUndoableInstrumentEdit;
            const TrackId laneTid = laneTimelineTrackId_;
            if (execute != nullptr)
            {
                execute(juce::String("Rename MIDI clip"), [this, laneTid, cid, text]() -> bool {
                    InstrumentRuntimeCoordinator& rc = owner_.instrumentRuntime_;
                    InstrumentTrackController* ctl = rc.getMidiClipControllerForTrack(laneTid);
                    if (ctl == nullptr || !ctl->hasInstrumentTrack())
                    {
                        return false;
                    }
                    const bool ok = ctl->renameInstrumentMidiClip(cid, text);
                    if (ok)
                    {
                        owner_.trackLanes_.repaint();
                    }
                    return ok;
                });
            }
            else if (InstrumentTrackController* const ac = activeControllerNullable(); ac != nullptr)
            {
                (void)ac->renameInstrumentMidiClip(cid, text);
            }
        }
        renameDismissInProgress_ = false;
        repaint();
    }

    void mouseMove(const juce::MouseEvent& e) override
    {
        if (trimLaneDragging_ || dragDragging_)
        {
            return;
        }

        restoreNormalCursorAfterInvalidMidiDrop();

        if (trimLaneGestureActive_)
        {
            setMouseCursor(juce::MouseCursor::LeftRightResizeCursor);
            return;
        }

        const bool hoverDirty = refreshMidiLaneTrimHoverAffordances(e.getPosition());
        if (hoverDirty)
        {
            repaint();
        }

        InstrumentTrackController* const ac = activeControllerNullable();
        if (ac == nullptr || owner_.trackLanes_.isInstrumentMidiClipMoveBlocked()
            || !timelineMappingAvailableForClipDrag_())
        {
            setMouseCursor(juce::MouseCursor::NormalCursor);
            return;
        }

        const auto laneContent = getLaneContentBounds();
        if (laneContent.isEmpty())
        {
            setMouseCursor(juce::MouseCursor::NormalCursor);
            return;
        }

        if (hoverLeftTrimHandleId_.has_value() || hoverRightTrimHandleId_.has_value())
        {
            setMouseCursor(juce::MouseCursor::LeftRightResizeCursor);
            return;
        }

        setMouseCursor(juce::MouseCursor::NormalCursor);
    }

    void mouseExit(const juce::MouseEvent& e) override
    {
        juce::ignoreUnused(e);
        const bool hoverDirty = refreshMidiLaneTrimHoverAffordances(std::nullopt);
        if (hoverDirty)
        {
            repaint();
        }
        if (!trimLaneDragging_ && !dragDragging_)
        {
            restoreNormalCursorAfterInvalidMidiDrop();
        }
    }

    void mouseDoubleClick(const juce::MouseEvent& e) override
    {
        if (e.mods.isMiddleButtonDown())
        {
            return;
        }
        // Double-click never renames: cancel any pending delayed rename open.
        ++renameArmGeneration_;
        mouseDownOnSelectedClipNameLabel_ = false;
        renameArmedClipId_ = 0;
        InstrumentTrackController* const ac = activeControllerNullable();
        if (ac == nullptr)
        {
            return;
        }

        if (auto* clip = hitTestClipAtEvent(e.position))
        {
            if (!ac->isClipSelected(clip->id))
            {
                ac->setSelectedClipIdsExclusive(clip->id);
            }
            else
            {
                ac->setActiveSelectedClipId(clip->id);
            }
            owner_.openMidiEditorForSelectedClips(laneTimelineTrackId_, clip->id);
            repaint();
            return;
        }

        createEmptyMidiClipAtEventAndOpenEditor(e);
    }

    /// Double-click on empty lane space: create a default-length empty MIDI clip at the (snapped) click
    /// position, select it, and open the MIDI editor so the user can start entering notes immediately.
    void createEmptyMidiClipAtEventAndOpenEditor(const juce::MouseEvent& e)
    {
        InstrumentTrackController* const ac = activeControllerNullable();
        if (ac == nullptr || !ac->hasInstrumentTrack())
        {
            return;
        }
        if (owner_.trackLanes_.isInstrumentMidiClipMoveBlocked() || !timelineMappingAvailableForClipDrag_()
            || !getLaneContentBounds().contains(e.getPosition()))
        {
            return;
        }

        const std::int64_t clickSample = laneTimelineSampleAtLocalX(e.getPosition());
        const std::int64_t startSample = snapTimelineSample(clickSample);

        const TrackId laneTid = laneTimelineTrackId_;
        auto createdId = std::make_shared<InstrumentMidiClipId>(0);
        auto createClip = [this, laneTid, startSample, createdId]() -> bool {
            InstrumentRuntimeCoordinator& rc = owner_.instrumentRuntime_;
            InstrumentTrackController* ctl = rc.getMidiClipControllerForTrack(laneTid);
            if (ctl == nullptr || !ctl->hasInstrumentTrack())
            {
                return false;
            }
            const InstrumentMidiClipId newId = ctl->createEmptyTimelineMidiClipAtSamples(startSample);
            if (newId == 0)
            {
                return false;
            }
            *createdId = newId;
            if (owner_.callbacks_.clearAudioAndOtherInstrumentSelectionsForMidiTrack != nullptr)
            {
                owner_.callbacks_.clearAudioAndOtherInstrumentSelectionsForMidiTrack(laneTid);
            }
            ctl->setSelectedClipIdsExclusive(newId);
            owner_.trackLanes_.repaint();
            owner_.inspector_.refreshFromSession();
            return true;
        };

        if (auto execute = owner_.callbacks_.executeUndoableInstrumentEdit; execute != nullptr)
        {
            execute(juce::String("Create MIDI clip"), std::move(createClip));
        }
        else
        {
            createClip();
        }

        if (*createdId != 0)
        {
            owner_.openMidiEditorForInstrumentClip(laneTimelineTrackId_, *createdId);
        }
        repaint();
    }

    [[nodiscard]] InstrumentTrackController* activeControllerNullable() const noexcept { return boundCtl_; }

    [[nodiscard]] bool timelineMappingAvailableForClipDrag_() const noexcept
    {
        const double spp = owner_.timelineViewport_.getSamplesPerPixel();
        return spp > 0.0 && std::isfinite(spp);
    }

    [[nodiscard]] std::int64_t laneTimelineSampleAtLocalX(juce::Point<int> localPt) const noexcept
    {
        const auto lc = getLaneContentBounds();
        const float relX = (float)(localPt.x - lc.getX());
        TimelineViewportModel& vp = owner_.timelineViewport_;
        const double spp = vp.getSamplesPerPixel();
        const std::int64_t visStart = vp.getVisibleStartSamples();
        if (!timelineMappingAvailableForClipDrag_())
        {
            return visStart;
        }
        return TimelineRulerView::xToSessionSampleClamped(relX, (float)lc.getWidth(), visStart, spp);
    }

    [[nodiscard]] std::int64_t snapTimelineSample(std::int64_t s) const noexcept
    {
        s = juce::jmax(std::int64_t{ 0 }, s);
        if (owner_.callbacks_.snapArrangementTimelineSample != nullptr)
        {
            return owner_.callbacks_.snapArrangementTimelineSample(s);
        }
        return s;
    }

    [[nodiscard]] std::int64_t earliestSelectedClipStartSamples(
        const InstrumentTrackController& ctl) const noexcept
    {
        std::int64_t minStart = std::numeric_limits<std::int64_t>::max();
        for (const InstrumentMidiClipId id : ctl.getSelectedClipIds())
        {
            if (const InstrumentMidiClip* c = ctl.getClipById(id))
            {
                minStart = juce::jmin(minStart, c->startSamples);
            }
        }
        return minStart;
    }

    /// The lane's content area. No extra vertical inset here: the ONLY vertical event margin is
    /// the shared `timeline_clip_chrome::kEventVerticalMargin` applied by the event-bounds
    /// helpers below, so for the same row height a MIDI event's outer top / bottom edges line up
    /// exactly with an audio clip's (`ClipWaveformView` uses the same margin on its local bounds).
    [[nodiscard]] juce::Rectangle<int> getLaneContentBounds() const
    {
        return getLocalBounds();
    }

    [[nodiscard]] juce::Rectangle<int> getEventBoundsForSessionSpan(std::int64_t startSamples,
                                                                   std::int64_t lengthSamples,
                                                                   juce::Rectangle<int> laneContent) const
    {
        using namespace mini_daw::timeline_clip_chrome;
        const auto band = laneContent.toFloat().reduced(0.0f, kEventVerticalMargin);
        TimelineViewportModel& vp = owner_.timelineViewport_;
        const double spp = vp.getSamplesPerPixel();
        const std::int64_t spanLen = juce::jmax(std::int64_t{ 1 }, lengthSamples);
        if (spp > 0.0 && std::isfinite(spp) && spanLen > 0)
        {
            const std::int64_t visStart = vp.getVisibleStartSamples();
            const float originX = band.getX();
            const std::int64_t len = juce::jmax(std::int64_t{ 1 }, spanLen);
            const std::int64_t anchor = juce::jmax(std::int64_t{ 0 }, startSamples);
            const float x0 = TimelineRulerView::sessionSampleToLocalX(anchor, originX, visStart, spp);
            const float x1
                = TimelineRulerView::sessionSampleToLocalX(anchor + len, originX, visStart, spp);
            float left = juce::jmin(x0, x1);
            float right = juce::jmax(x0, x1);
            constexpr float minW = 40.0f;
            if (right - left < minW)
            {
                const float mid = 0.5f * (left + right);
                left = mid - minW * 0.5f;
                right = mid + minW * 0.5f;
            }
            // The frame uses the same session x as the note bars. The lane's graphics clip cuts both
            // to the viewport; pinning the rect to the band made a partly off-screen event look
            // stationary while its notes slid inside it.
            if (right <= band.getX() + 0.5f || left >= band.getRight() - 0.5f)
            {
                return {};
            }
            const int y = juce::roundToInt(band.getY());
            const int h = juce::jmax(1, juce::roundToInt(band.getHeight()));
            return { juce::roundToInt(left), y, juce::jmax(1, juce::roundToInt(right - left)), h };
        }
        return {};
    }

    [[nodiscard]] juce::Rectangle<int> getEventBoundsForClip(const InstrumentMidiClip& c,
                                                             juce::Rectangle<int> laneContent,
                                                             std::int64_t previewMoveDeltaSamples,
                                                             const std::optional<std::int64_t>& spanStartOverride = {},
                                                             const std::optional<std::int64_t>& spanLengthOverride = {}) const
    {
        using namespace mini_daw::timeline_clip_chrome;
        const auto band = laneContent.toFloat().reduced(0.0f, kEventVerticalMargin);
        TimelineViewportModel& vp = owner_.timelineViewport_;
        const double spp = vp.getSamplesPerPixel();
        const std::int64_t spanLen = spanLengthOverride.has_value()
                                         ? juce::jmax(std::int64_t{ 1 }, *spanLengthOverride)
                                         : c.lengthSamples;
        if (spp > 0.0 && std::isfinite(spp) && spanLen > 0)
        {
            const std::int64_t visStart = vp.getVisibleStartSamples();
            const float originX = band.getX();
            const std::int64_t len = juce::jmax(std::int64_t{ 1 }, spanLen);
            const std::int64_t anchor
                = spanStartOverride.has_value()
                      ? juce::jmax(std::int64_t{ 0 }, *spanStartOverride)
                      : juce::jmax(std::int64_t{ 0 }, c.startSamples + previewMoveDeltaSamples);
            const float x0 = TimelineRulerView::sessionSampleToLocalX(anchor, originX, visStart, spp);
            const float x1 = TimelineRulerView::sessionSampleToLocalX(
                anchor + len, originX, visStart, spp);
            float left = juce::jmin(x0, x1);
            float right = juce::jmax(x0, x1);
            constexpr float minW = 40.0f;
            if (right - left < minW)
            {
                const float mid = 0.5f * (left + right);
                left = mid - minW * 0.5f;
                right = mid + minW * 0.5f;
            }
            // Same unclamped session rect as `getEventBoundsForSessionSpan` (ghosts included).
            if (right <= band.getX() + 0.5f || left >= band.getRight() - 0.5f)
            {
                return {};
            }
            const int y = juce::roundToInt(band.getY());
            const int h = juce::jmax(1, juce::roundToInt(band.getHeight()));
            return { juce::roundToInt(left), y, juce::jmax(1, juce::roundToInt(right - left)), h };
        }

        const int laneCW = juce::jmax(1, juce::roundToInt(band.getWidth()));
        const float s = (float)c.laneStartFractionPermille / 1000.f;
        const float e = (float)c.laneEndFractionPermille / 1000.f;
        const float span = juce::jlimit(0.02f, 1.f, e - s);
        int w = juce::roundToInt((float)laneCW * span);
        w = juce::jmax(40, juce::jmin(w, laneCW));
        const int minX0 = juce::roundToInt(band.getX());
        const int maxX0 = juce::roundToInt(band.getRight()) - w;
        if (maxX0 < minX0)
        {
            return {};
        }
        const int avail = juce::jmax(0, maxX0 - minX0);
        const int x0 = minX0 + (avail > 0 ? juce::roundToInt(s * (float)avail) : 0);
        const int clampedX0 = juce::jlimit(minX0, maxX0, x0);
        const int y = juce::roundToInt(band.getY());
        const int h = juce::jmax(1, juce::roundToInt(band.getHeight()));
        return { clampedX0, y, w, h };
    }

    [[nodiscard]] InstrumentMidiClip* hitTestClipAtEvent(juce::Point<float> pos) const
    {
        const auto laneContent = getLaneContentBounds();
        if (!laneContent.contains(pos.toInt()))
        {
            return nullptr;
        }

        InstrumentTrackController* const ac = activeControllerNullable();
        if (ac == nullptr)
        {
            return nullptr;
        }

        // Match paint z-order: clips draw oldest→newest; prefer topmost hit so a pasted clip is not
        // shadowed by another clip's minimum-width hit rectangle.
        const auto& clips = ac->getClips();
        for (auto it = clips.rbegin(); it != clips.rend(); ++it)
        {
            auto* c = it->get();
            if (c == nullptr)
            {
                continue;
            }

            if (getEventBoundsForClip(*c, laneContent, 0).contains(pos.toInt()))
            {
                return c;
            }
        }

        return nullptr;
    }

    [[nodiscard]] bool refreshMidiLaneTrimHoverAffordances(const std::optional<juce::Point<int>>& localPos)
    {
        const auto assignAndDiff = [&](std::optional<InstrumentMidiClipId> cue,
                                       std::optional<InstrumentMidiClipId> left,
                                       std::optional<InstrumentMidiClipId> right) -> bool {
            const bool changed = (cue != hoverEventTrimCueId_) || (left != hoverLeftTrimHandleId_)
                                 || (right != hoverRightTrimHandleId_);
            hoverEventTrimCueId_ = cue;
            hoverLeftTrimHandleId_ = left;
            hoverRightTrimHandleId_ = right;
            return changed;
        };

        if (!localPos.has_value())
        {
            return assignAndDiff(std::nullopt, std::nullopt, std::nullopt);
        }

        if (trimLaneDragging_ || dragDragging_)
        {
            return assignAndDiff(std::nullopt, std::nullopt, std::nullopt);
        }

        InstrumentTrackController* const ac = activeControllerNullable();
        if (ac == nullptr || owner_.trackLanes_.isInstrumentMidiClipMoveBlocked()
            || !timelineMappingAvailableForClipDrag_())
        {
            return assignAndDiff(std::nullopt, std::nullopt, std::nullopt);
        }

        const auto laneContent = getLaneContentBounds();
        if (laneContent.isEmpty())
        {
            return assignAndDiff(std::nullopt, std::nullopt, std::nullopt);
        }

        std::optional<InstrumentMidiClipId> newCue;
        std::optional<InstrumentMidiClipId> newL;
        std::optional<InstrumentMidiClipId> newR;

        const auto& clips = ac->getClips();
        for (auto it = clips.rbegin(); it != clips.rend(); ++it)
        {
            const auto* c = it->get();
            if (c == nullptr)
            {
                continue;
            }
            const auto eb = getEventBoundsForClip(*c, laneContent, 0);
            if (eb.isEmpty() || !eb.contains(localPos->toInt()))
            {
                continue;
            }
            const int px = localPos->x;
            const bool leftZone = px <= eb.getX() + kTrimLaneEdgeHitPx;
            const bool rightZone = px >= eb.getRight() - kTrimLaneEdgeHitPx;
            if (leftZone)
            {
                newL = c->id;
            }
            else if (rightZone)
            {
                newR = c->id;
            }
            else
            {
                newCue = c->id;
            }
            break;
        }

        return assignAndDiff(newCue, newL, newR);
    }

    InstrumentTimelineRowCoordinator& owner_;
    InstrumentTrackController* boundCtl_ = nullptr;
    /// See `cachedNotePitchRangeForClip`: clip id → (note count, min pitch, max pitch).
    std::unordered_map<InstrumentMidiClipId, std::tuple<std::size_t, int, int>> notePitchRangeCache_;
    TrackId laneTimelineTrackId_ = kInvalidTrackId;

    bool dragCouldMove_ = false;
    bool arrangementGestureOwned_ = false;
    InstrumentMidiClipId arrangementGestureClipId_ = 0;
    std::int64_t arrangementGestureClipStart_ = 0;
    bool dragDragging_ = false;
    // Explorer-style inline clip rename (mirrors `ClipWaveformView`): a slow second click on the
    // top-left name label of the already-selected clip opens a `TextEditor` (Return commits,
    // Escape cancels, focus loss commits). `renameArmGeneration_` invalidates the pending delayed
    // open on any newer press so a fast double-click (opens the MIDI editor) never renames.
    std::unique_ptr<juce::TextEditor> clipRenameEditor_;
    InstrumentMidiClipId renameEditingClipId_ = 0;
    InstrumentMidiClipId renameArmedClipId_ = 0;
    bool mouseDownOnSelectedClipNameLabel_ = false;
    int renameArmGeneration_ = 0;
    bool renameDismissInProgress_ = false;
    juce::Point<int> dragMouseDownLocal_;
    juce::Point<float> dragMouseDownScreen_{};
    std::int64_t dragEffectivePreviewDeltaSamples_ = 0;
    bool cursorOverriddenForInvalidMidiDrop_ = false;

    bool trimLaneGestureActive_ = false;
    bool trimLaneDragging_ = false;
    bool trimLaneLeftEdge_ = false;
    InstrumentMidiClipId trimLaneClipId_ = 0;
    std::int64_t trimLaneInitialStartSamples_ = 0;
    std::int64_t trimLaneInitialLengthSamples_ = 0;
    std::int64_t trimLanePreviewStartSamples_ = 0;
    std::int64_t trimLanePreviewLengthSamples_ = 0;
    bool trimLanePublishedDuringDrag_ = false;
    std::vector<ProjectFileExperimentalInstrumentTrackV1> trimLaneUndoBefore_;

    std::optional<InstrumentMidiClipId> hoverEventTrimCueId_;
    std::optional<InstrumentMidiClipId> hoverLeftTrimHandleId_;
    std::optional<InstrumentMidiClipId> hoverRightTrimHandleId_;

    std::vector<std::pair<std::int64_t, std::int64_t>> crossTrackDropGhostSpans_;

    void clearCrossTrackDropGhost() noexcept { crossTrackDropGhostSpans_.clear(); }

    void setCrossTrackDropGhost(std::vector<std::pair<std::int64_t, std::int64_t>> spans) noexcept
    {
        crossTrackDropGhostSpans_ = std::move(spans);
        repaint();
    }

    void appendVisibleEventRects(
        std::vector<InstrumentTimelineRowCoordinator::VisibleMidiEventRect>& out) const
    {
        if (getWidth() <= 0 || getHeight() <= 0 || boundCtl_ == nullptr)
        {
            return;
        }
        const auto laneContent = getLaneContentBounds();
        const juce::Point<int> origin = getPosition();
        for (const auto& clipPtr : boundCtl_->getClips())
        {
            const InstrumentMidiClip* const clip = clipPtr.get();
            if (clip == nullptr || clip->lengthSamples <= 0)
            {
                continue;
            }
            const auto eb = getEventBoundsForClip(*clip, laneContent, 0);
            if (eb.isEmpty())
            {
                continue;
            }
            InstrumentTimelineRowCoordinator::VisibleMidiEventRect row;
            row.trackId = laneTimelineTrackId_;
            row.clipId = clip->id;
            row.boundsInParent = eb.translated(origin.x, origin.y);
            out.push_back(row);
        }
    }

    [[nodiscard]] bool hasCrossTrackDropGhost() const noexcept { return !crossTrackDropGhostSpans_.empty(); }
};

InstrumentTimelineRowCoordinator::InstrumentTimelineRowCoordinator(
    Session& session,
    Transport& transport,
    TrackLanesView& trackLanesView,
    InspectorView& inspectorView,
    TimelineViewportModel& timelineViewport,
    InstrumentRuntimeCoordinator& instrumentRuntime,
    Callbacks callbacks)
    : session_(session)
    , transport_(transport)
    , trackLanes_(trackLanesView)
    , inspector_(inspectorView)
    , timelineViewport_(timelineViewport)
    , instrumentRuntime_(instrumentRuntime)
    , callbacks_(std::move(callbacks))
{
}

InstrumentTimelineRowCoordinator::~InstrumentTimelineRowCoordinator() = default;

void InstrumentTimelineRowCoordinator::refreshMidiEditorInstrumentUiIfOpen()
{
    if (callbacks_.refreshMidiEditorInstrumentUiIfOpen != nullptr)
    {
        callbacks_.refreshMidiEditorInstrumentUiIfOpen();
    }
}

void InstrumentTimelineRowCoordinator::openMidiEditorForInstrumentClip(const TrackId timelineInstrumentTrackId,
                                                                       const InstrumentMidiClipId clipId)
{
    if (callbacks_.openMidiEditorForInstrumentClip != nullptr)
    {
        callbacks_.openMidiEditorForInstrumentClip(timelineInstrumentTrackId, clipId);
    }
}

void InstrumentTimelineRowCoordinator::openMidiEditorForSelectedClips(const TrackId activeTrack,
                                                                      const InstrumentMidiClipId activeClip)
{
    std::vector<std::pair<TrackId, InstrumentMidiClipId>> members;
    std::vector<ArrangementEventId> selection;
    trackLanes_.copyArrangementEventSelection(selection);
    members.reserve(selection.size());
    for (const ArrangementEventId& id : selection)
    {
        if (id.kind != ArrangementEventKind::MidiClip || id.eventId == 0 || id.trackId == kInvalidTrackId)
        {
            continue;
        }
        members.emplace_back(id.trackId, static_cast<InstrumentMidiClipId>(id.eventId));
    }
    bool containsActive = false;
    for (const auto& member : members)
    {
        if (member.first == activeTrack && member.second == activeClip)
        {
            containsActive = true;
            break;
        }
    }
    if (!containsActive && activeClip != 0)
    {
        members.emplace_back(activeTrack, activeClip);
    }
    if (callbacks_.openMidiEditorForInstrumentClips != nullptr)
    {
        callbacks_.openMidiEditorForInstrumentClips(activeTrack, activeClip, members);
        return;
    }
    openMidiEditorForInstrumentClip(activeTrack, activeClip);
}

std::optional<TrackId> InstrumentTimelineRowCoordinator::instrumentMidiLaneHitAtScreen(
    const juce::Point<float> screenPt) const noexcept
{
    const std::shared_ptr<const SessionSnapshot> snap = session_.loadSessionSnapshotForAudioThread();
    if (snap == nullptr)
    {
        return std::nullopt;
    }
    const juce::Point<int> p{ juce::roundToInt(screenPt.x), juce::roundToInt(screenPt.y) };
    const juce::Point<int> inLanes = trackLanes_.getLocalPoint(nullptr, p);
    for (int ti = 0; ti < snap->getNumTracks(); ++ti)
    {
        const Track& tr = snap->getTrack(ti);
        // Every row that owns timeline MIDI clips is a legal drop target, so a clip can be dragged
        // between instrument rows and plain TrackKind::Midi rows in both directions.
        if (!trackKindOwnsTimelineMidiClips(tr.getKind()))
        {
            continue;
        }
        const TrackId tid = tr.getId();
        const auto it = instrumentMidiEventLanesByTrackId_.find(tid);
        if (it == instrumentMidiEventLanesByTrackId_.end() || it->second == nullptr)
        {
            continue;
        }
        if (it->second->getBounds().contains(inLanes) || it->second->getScreenBounds().contains(p))
        {
            return tid;
        }
    }
    return std::nullopt;
}

void InstrumentTimelineRowCoordinator::clearInstrumentMidiCrossTrackDropGhosts() noexcept
{
    bool changed = false;
    for (auto& kv : instrumentMidiEventLanesByTrackId_)
    {
        if (kv.second != nullptr && kv.second->hasCrossTrackDropGhost())
        {
            kv.second->clearCrossTrackDropGhost();
            changed = true;
        }
    }
    if (changed)
    {
        repaintInstrumentTrackRow();
    }
}

void InstrumentTimelineRowCoordinator::collectVisibleMidiEventRects(
    std::vector<VisibleMidiEventRect>& out) const
{
    for (const auto& kv : instrumentMidiEventLanesByTrackId_)
    {
        if (kv.second != nullptr)
        {
            kv.second->appendVisibleEventRects(out);
        }
    }
}

void InstrumentTimelineRowCoordinator::setArrangementGroupMidiGhosts(
    const std::vector<std::pair<TrackId, std::vector<std::pair<std::int64_t, std::int64_t>>>>& perTrack) noexcept
{
    for (auto& kv : instrumentMidiEventLanesByTrackId_)
    {
        if (kv.second != nullptr)
        {
            kv.second->clearCrossTrackDropGhost();
            kv.second->repaint();
        }
    }
    for (const auto& row : perTrack)
    {
        auto it = instrumentMidiEventLanesByTrackId_.find(row.first);
        if (it != instrumentMidiEventLanesByTrackId_.end() && it->second != nullptr && !row.second.empty())
        {
            it->second->setCrossTrackDropGhost(row.second);
        }
    }
}

void InstrumentTimelineRowCoordinator::syncInstrumentMidiCrossTrackDropGhostPreview(
    const TrackId dragSourceTrackId,
    const std::optional<TrackId> hoverDestTrackId,
    std::vector<std::pair<std::int64_t, std::int64_t>> sessionStartLenSamples) noexcept
{
    for (auto& kv : instrumentMidiEventLanesByTrackId_)
    {
        if (kv.second != nullptr)
        {
            kv.second->clearCrossTrackDropGhost();
        }
    }

    const bool show = hoverDestTrackId.has_value() && *hoverDestTrackId != kInvalidTrackId
                      && *hoverDestTrackId != dragSourceTrackId && !sessionStartLenSamples.empty();
    if (show)
    {
        auto it = instrumentMidiEventLanesByTrackId_.find(*hoverDestTrackId);
        if (it != instrumentMidiEventLanesByTrackId_.end() && it->second != nullptr)
        {
            it->second->setCrossTrackDropGhost(std::move(sessionStartLenSamples));
        }
    }
}

void InstrumentTimelineRowCoordinator::repaintInstrumentTrackRow()
{
    for (auto& kv : instrumentTrackHeadersByTrackId_)
    {
        if (kv.second != nullptr)
        {
            kv.second->repaint();
        }
    }
    for (auto& kv : instrumentMidiEventLanesByTrackId_)
    {
        if (kv.second != nullptr)
        {
            kv.second->repaint();
        }
    }
}

void InstrumentTimelineRowCoordinator::repaintLiveTakePreviewGrowth(const double /*displaySamples*/) noexcept
{
    if (callbacks_.liveMidiTakePreviewForTrack == nullptr)
    {
        return;
    }
    for (auto& kv : instrumentMidiEventLanesByTrackId_)
    {
        if (kv.second != nullptr)
        {
            kv.second->repaintLiveTakePreviewGrowthForFrame();
        }
    }
}

std::optional<std::pair<int, int>> InstrumentTimelineRowCoordinator::liveTakePreviewPixelSpanForDiagnostics(
    const TrackId tid) const
{
    const auto it = instrumentMidiEventLanesByTrackId_.find(tid);
    if (it == instrumentMidiEventLanesByTrackId_.end() || it->second == nullptr)
    {
        return std::nullopt;
    }
    return it->second->liveTakePreviewPixelSpan();
}

void InstrumentTimelineRowCoordinator::rewireInstrumentTrackRenameHandlers() noexcept
{
    for (auto& kv : instrumentTrackHeadersByTrackId_)
    {
        TrackHeaderView* const h = kv.second.get();
        if (h == nullptr)
        {
            continue;
        }
        const TrackId laneTid = kv.first;
        h->patchRenameCallbacks(
            [this] { return !trackLanes_.isStructuralTimelineEditBlocked(); },
            [this, laneTid](const juce::String raw) -> bool {
                return trackLanes_.invokeUndoableRenameTrackRequested(laneTid, raw);
            });
    }
}

void InstrumentTimelineRowCoordinator::tearDownExperimentalInstrumentTimelineUiForTrack(const TrackId tid) noexcept
{
    if (tid == kInvalidTrackId)
    {
        return;
    }
    // Detach from the lanes view while the components are still alive: its attachment map stores
    // raw header/lane pointers, and a later sync would call getParentComponent() on freed
    // components (UAF crash seen on Delete Track after project load).
    trackLanes_.detachInstrumentTimelineRowForTrack(tid);
    instrumentMidiEventLanesByTrackId_.erase(tid);
    instrumentTrackHeadersByTrackId_.erase(tid);
}

void InstrumentTimelineRowCoordinator::clearInstrumentTimelineLanesAndHeaders() noexcept
{
    instrumentMidiEventLanesByTrackId_.clear();
    instrumentTrackHeadersByTrackId_.clear();
}

void InstrumentTimelineRowCoordinator::tickStructuralEditBlockedHeaderStripRepaint(
    const bool structuralTimelineEditBlockedUi) noexcept
{
    if (structuralTimelineEditBlockedUi != lastStructuralTimelineBlockedForHeaderStripUi_)
    {
        lastStructuralTimelineBlockedForHeaderStripUi_ = structuralTimelineEditBlockedUi;
        for (auto& kv : instrumentTrackHeadersByTrackId_)
        {
            if (kv.second != nullptr)
            {
                kv.second->repaint();
            }
        }
        trackLanes_.repaint();
    }
}

void InstrumentTimelineRowCoordinator::syncInstrumentTimelineRowAttachmentToSession() noexcept
{
    std::vector<InstrumentTimelineAttachment> rows;
    const std::shared_ptr<const SessionSnapshot> snap = session_.loadSessionSnapshotForAudioThread();
    if (snap != nullptr)
    {
        for (int ti = 0; ti < snap->getNumTracks(); ++ti)
        {
            const Track& tr = snap->getTrack(ti);
            // TrackKind::Midi rows reuse the instrument timeline row UI (header + MIDI event
            // lane); their controller is the plugin-less MIDI content controller.
            if (tr.getKind() != TrackKind::Instrument && tr.getKind() != TrackKind::Midi)
            {
                continue;
            }
            const TrackId laneTid = tr.getId();
            InstrumentTrackController* ctl = instrumentRuntime_.getMidiClipControllerForTrack(laneTid);
            if (ctl == nullptr || !ctl->hasInstrumentTrack()
                || ctl->getExperimentalInstrumentDomainTrackId() != laneTid)
            {
                continue;
            }
            ensureInstrumentTimelineHeaderAndLaneForTrack(laneTid);
            auto itLane = instrumentMidiEventLanesByTrackId_.find(laneTid);
            auto itHdr = instrumentTrackHeadersByTrackId_.find(laneTid);
            if (itLane == instrumentMidiEventLanesByTrackId_.end() || itLane->second == nullptr
                || itHdr == instrumentTrackHeadersByTrackId_.end() || itHdr->second == nullptr)
            {
                continue;
            }
            itLane->second->attachControllerIfStillValid(ctl);
            rows.push_back(
                InstrumentTimelineAttachment{ laneTid, ctl, itHdr->second.get(), itLane->second.get() });
        }
    }
    trackLanes_.syncInstrumentTimelineAttachments(rows);
}

void InstrumentTimelineRowCoordinator::ensureInstrumentTimelineHeaderAndLaneForTrack(const TrackId tid)
{
    if (tid == kInvalidTrackId)
    {
        return;
    }
    InstrumentTrackController* ctl = instrumentRuntime_.getMidiClipControllerForTrack(tid);
    if (ctl == nullptr || !ctl->hasInstrumentTrack())
    {
        return;
    }

    auto itLaneExisting = instrumentMidiEventLanesByTrackId_.find(tid);
    if (itLaneExisting == instrumentMidiEventLanesByTrackId_.end())
    {
        auto lane = std::make_unique<MidiEventLane>(*this, ctl, tid);
        instrumentMidiEventLanesByTrackId_.emplace(tid, std::move(lane));
    }
    else if (itLaneExisting->second != nullptr)
    {
        itLaneExisting->second->attachControllerIfStillValid(ctl);
    }

    auto itHdr = instrumentTrackHeadersByTrackId_.find(tid);
    if (itHdr != instrumentTrackHeadersByTrackId_.end() && itHdr->second != nullptr)
    {
        return;
    }

    const TrackId laneTid = tid;

    TrackHeaderModelProvider modelProvider = [this, ctl, laneTid]() -> TrackHeaderModel {
        TrackHeaderModel m;
        ExperimentalInstrumentHost* mh = instrumentRuntime_.getInstrumentHostForTrack(laneTid);
        m.subtitle = {};
        m.active = ctl->isActive();
        m.armed = false;
        m.muted = ctl->isMuted();
        m.off = !ctl->isPowerOn();
        m.powerInteractable = !trackLanes_.isStructuralTimelineEditBlocked();
        m.muteInteractable = true;
        m.armInteractable = false;
        bool isInstrumentDestinationRow = false;
        bool acceptsLiveMidi = false;
        if (const auto sn = session_.loadSessionSnapshotForAudioThread())
        {
            const int idx = sn->findTrackIndexById(laneTid);
            if (idx >= 0)
            {
                m.name = sn->getTrack(idx).getName();
                m.trackNameRenameEnabled = (sn->getTrack(idx).getKind() != TrackKind::Master);
                isInstrumentDestinationRow = (sn->getTrack(idx).getKind() == TrackKind::Instrument);
                acceptsLiveMidi = trackKindAcceptsLiveMidiInput(sn->getTrack(idx).getKind());
            }
            else
            {
                m.name = juce::String("Track ") + juce::String((juce::int64)laneTid);
                m.trackNameRenameEnabled = true;
            }
        }
        else
        {
            m.name = juce::String("Track ") + juce::String((juce::int64)laneTid);
            m.trackNameRenameEnabled = true;
        }
        m.instrumentEditorAvailable = mh != nullptr && mh->hasInstrument();
        // P2 alternatives button: ONLY instrument destination rows own Primary/Secondary/proxy
        // configuration (including when the Primary is missing). This builder also creates
        // headers for plugin-less TrackKind::Midi content rows — those must never show the
        // button (kind-checked here on every model poll, so there is no transient flash).
        m.instrumentAlternativesAvailable = isInstrumentDestinationRow;
        // Monitor / Arm cells: live MIDI monitoring and MIDI recording for Instrument AND Midi
        // rows (runtime flags owned by the live-MIDI coordinator; both start OFF per project).
        // Without the seam installed the old chrome remains: a disabled placeholder on
        // instrument rows, no Monitor cell on Midi rows. Kind-checked on every model poll.
        const bool liveMidiWired = callbacks_.isLiveMidiMonitorEnabled != nullptr
                                   && callbacks_.toggleLiveMidiMonitor != nullptr
                                   && callbacks_.isLiveMidiRecordArmed != nullptr
                                   && callbacks_.toggleLiveMidiRecordArm != nullptr;
        if (acceptsLiveMidi && liveMidiWired)
        {
            m.monitorAvailable = true;
            m.monitorInteractable = true;
            m.monitorEnabled = callbacks_.isLiveMidiMonitorEnabled(laneTid);
            m.armInteractable = true;
            m.armed = callbacks_.isLiveMidiRecordArmed(laneTid);
            m.midiActivity = callbacks_.isLiveMidiActive != nullptr && callbacks_.isLiveMidiActive(laneTid);
        }
        else
        {
            m.monitorAvailable = isInstrumentDestinationRow;
            m.monitorEnabled = false;
            m.monitorInteractable = false;
        }
        if (callbacks_.soloUiHooks.displayState != nullptr)
        {
            const TrackSoloDisplayState st = callbacks_.soloUiHooks.displayState(laneTid);
            m.soloAvailable = true; // Instrument AND Midi rows solo
            m.soloed = st.soloed;
            m.soloSilenced = st.soloSilenced;
            m.muteLockedBySolo = st.muteLocked;
        }
        m.headerMultiSelected = trackLanes_.isHeaderMultiSelected(laneTid);
        m.visualGroupMember = trackLanes_.isTrackInDisplayableVisualGroup(laneTid);
        trackLanes_.fillCommonHeaderModelFields(m, laneTid);
        return m;
    };

    auto repaintExtras = [this] {
        repaintInstrumentTrackRow();
        trackLanes_.repaint();
        inspector_.refreshFromSession();
    };

    TrackHeaderCallbacks callbacks;
    callbacks.onActivateName = [this, ctl, laneTid, repaintExtras] {
        instrumentRuntime_.deactivateAllKeyedAndStagingControllers();
        session_.setActiveTrack(laneTid);
        ctl->setActive(true);
        repaintExtras();
    };
    callbacks.onHeaderSelectionClick = [this, laneTid](const bool shiftRange) {
        trackLanes_.handleHeaderSelectionClick(laneTid, shiftRange);
    };
    callbacks.onToggleMute = [ctl, laneTid, this, repaintExtras] {
        ctl->setMuted(!ctl->isMuted());
        session_.setActiveTrack(laneTid);
        repaintExtras();
    };
    callbacks.onToggleSolo = [laneTid, this, repaintExtras] {
        if (callbacks_.soloUiHooks.toggleSolo != nullptr)
        {
            callbacks_.soloUiHooks.toggleSolo(laneTid);
        }
        session_.setActiveTrack(laneTid);
        repaintExtras();
    };
    callbacks.onTogglePower = [ctl, laneTid, this, repaintExtras]() -> bool {
        if (trackLanes_.isStructuralTimelineEditBlocked())
        {
            return false;
        }
        if (ctl->isPowerOn())
        {
            ctl->setPowerOn(false);
        }
        else if (!trackLanes_.requestTrackPowerOn(laneTid))
        {
            return false;
        }
        session_.setActiveTrack(laneTid);
        repaintExtras();
        return true;
    };
    // Arm / Monitor: runtime flags in the live-MIDI coordinator. Selecting a row never arms it
    // and arming never switches monitoring on — the two are independent by design. Like Mute,
    // Power and the audio rows' R / speaker, clicking the cell also ACTIVATES the row so the
    // Inspector (MIDI Input / Input Channel, status) shows the row whose buttons were just
    // pressed — the 1.1.10 cells left the previously active row in the Inspector, so a MIDI
    // Input chosen right after clicking R landed on another track.
    callbacks.onToggleArm = [this, laneTid, repaintExtras] {
        if (callbacks_.toggleLiveMidiRecordArm != nullptr)
        {
            callbacks_.toggleLiveMidiRecordArm(laneTid);
            session_.setActiveTrack(laneTid);
            repaintExtras();
        }
    };
    callbacks.onToggleMonitor = [this, laneTid, repaintExtras] {
        if (callbacks_.toggleLiveMidiMonitor != nullptr)
        {
            callbacks_.toggleLiveMidiMonitor(laneTid);
            session_.setActiveTrack(laneTid);
            repaintExtras();
        }
    };
    callbacks.onOpenInstrumentEditor = [this, laneTid] {
        if (ExperimentalInstrumentHost* h = instrumentRuntime_.getInstrumentHostForTrack(laneTid))
        {
            h->openNativeEditor();
        }
    };
    callbacks.onShowInstrumentAlternatives = [this, laneTid](juce::Rectangle<int> screenAnchor) {
        if (callbacks_.showInstrumentAlternativesForTrack != nullptr)
        {
            callbacks_.showInstrumentAlternativesForTrack(laneTid, screenAnchor);
        }
    };
    callbacks.onShowColourMenu = [this, laneTid](TrackHeaderView&, const juce::Rectangle<int> anchor) {
        trackLanes_.showTrackColourMenuForTrack(laneTid, anchor);
    };
    callbacks.onShowContextMenu = [this, laneTid, repaintExtras](TrackHeaderView& self, const juce::MouseEvent&) {
        // Groups spec §2: right-click inside the header multi-selection keeps it; outside it
        // selects the clicked row first.
        trackLanes_.applyHeaderRightClickSelectionPolicy(laneTid);
        session_.setActiveTrack(laneTid);
        instrumentRuntime_.setKeyedInstrumentControllersActiveExclusive(laneTid);
        repaintExtras();

        juce::PopupMenu menu;
        constexpr int kDeleteTrackMenuId = 1;
        constexpr int kImportMidiFileMenuId = 3;
        constexpr int kRescanDescriptionsMenuId = 2;
        constexpr int kDuplicateTrackMenuId = 4;
        constexpr int kCreateCollapsibleGroupMenuId = 5;
        const bool editLocked = trackLanes_.isStructuralTimelineEditBlocked();
        juce::PopupMenu::Item deleteItem;
        deleteItem.itemID = kDeleteTrackMenuId;
        deleteItem.text = trackLanes_.deleteTrackMenuItemText(laneTid);
        deleteItem.isEnabled = !editLocked;
        menu.addItem(deleteItem);
        menu.addItem(TrackLanesView::makeDuplicateTrackMenuItem(kDuplicateTrackMenuId, editLocked));
        trackLanes_.appendCreateCollapsibleGroupMenuItem(menu, kCreateCollapsibleGroupMenuId);
        juce::PopupMenu::Item importMidiItem;
        importMidiItem.itemID = kImportMidiFileMenuId;
        importMidiItem.text = "Import MIDI file...";
        importMidiItem.isEnabled = !editLocked;
        menu.addItem(importMidiItem);
        menu.addSeparator();
        juce::PopupMenu::Item rescanItem;
        rescanItem.itemID = kRescanDescriptionsMenuId;
        rescanItem.text = "Rescan plugin description (out-of-process)…";
        rescanItem.isEnabled = !editLocked;
        menu.addItem(rescanItem);

        juce::Component::SafePointer<TrackLanesView> safeLanes(&trackLanes_);
        auto rescan = callbacks_.runExperimentalInstrumentPluginDescriptionRescanForTrack;
        auto runMidiImport = callbacks_.runInstrumentMidiFileImportForTrack;
        menu.showMenuAsync(
            juce::PopupMenu::Options().withTargetComponent(&self),
            [safeLanes,
             laneTid,
             kDeleteTrackMenuId,
             kDuplicateTrackMenuId,
             kCreateCollapsibleGroupMenuId,
             kImportMidiFileMenuId,
             kRescanDescriptionsMenuId,
             rescan,
             runMidiImport](const int result) {
                if (safeLanes == nullptr || result == 0)
                {
                    return;
                }
                if (result == kDeleteTrackMenuId)
                {
                    safeLanes->requestDeleteTrackForHeaderMenu(laneTid);
                    return;
                }
                if (result == kDuplicateTrackMenuId)
                {
                    safeLanes->requestDuplicateTrackForHeaderMenu(laneTid);
                    return;
                }
                if (result == kCreateCollapsibleGroupMenuId)
                {
                    safeLanes->requestCreateCollapsibleGroupFromSelection();
                    return;
                }
                if (result == kImportMidiFileMenuId)
                {
                    if (runMidiImport != nullptr)
                    {
                        runMidiImport(laneTid);
                    }
                    return;
                }
                if (result == kRescanDescriptionsMenuId)
                {
                    if (rescan != nullptr)
                    {
                        rescan(laneTid);
                    }
                }
            });
    };

    callbacks.onRowHeightDrag = [this, laneTid](const int startH, const int delta) {
        trackLanes_.applyTrackRowHeightDelta(laneTid, startH, delta);
    };
    callbacks.onRowHeightDragEnd = [this, laneTid, ctl] {
        trackLanes_.snapTrackHeaderRowHeightAfterResize(laneTid, false);
    };
    callbacks.canBeginRenameTrack = [this, laneTid]() {
        if (trackLanes_.isInstrumentMidiClipMoveBlocked())
        {
            return false;
        }
        if (const auto snap = session_.loadSessionSnapshotForAudioThread())
        {
            const int idx = snap->findTrackIndexById(laneTid);
            if (idx >= 0 && snap->getTrack(idx).getKind() == TrackKind::Master)
            {
                return false;
            }
        }
        return true;
    };
    callbacks.onCommitRenameTrack = [this, laneTid](const juce::String raw) -> bool {
        return trackLanes_.invokeUndoableRenameTrackRequested(laneTid, raw);
    };

    auto hdr = std::make_unique<TrackHeaderView>(
        std::move(modelProvider), std::move(callbacks), kInvalidTrackId, std::nullopt);
    instrumentTrackHeadersByTrackId_[tid] = std::move(hdr);
}

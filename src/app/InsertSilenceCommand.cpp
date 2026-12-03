#include "app/InsertSilenceCommand.h"

#include "app/UndoRedoCoordinator.h"
#include "domain/Session.h"
#include "instruments/InstrumentTrackController.h"

namespace
{
    /// Instrument and MIDI rows: the rows whose clips live in a clip controller (same set as the
    /// musical undo snapshot).
    template <typename Fn>
    void forEachClipControllerRow(const Session& session,
                                  const std::function<InstrumentTrackController*(TrackId)>& lookup,
                                  Fn&& fn)
    {
        const auto snap = session.loadSessionSnapshotForAudioThread();
        if (snap == nullptr || lookup == nullptr)
        {
            return;
        }
        for (int i = 0; i < snap->getNumTracks(); ++i)
        {
            const Track& tr = snap->getTrack(i);
            if (!trackKindOwnsTimelineMidiClips(tr.getKind()))
            {
                continue;
            }
            if (InstrumentTrackController* ctl = lookup(tr.getId()); ctl != nullptr && ctl->hasInstrumentTrack())
            {
                fn(tr.getId(), *ctl);
            }
        }
    }
} // namespace

int InsertSilenceCommand::barContaining(const std::int64_t sample) const
{
    if (deps_.session == nullptr || deps_.sampleRate == nullptr)
    {
        return 1;
    }
    return insert_silence::barContainingSample(sample, deps_.session->getProjectMusicalTime(), deps_.sampleRate());
}

std::optional<insert_silence::Plan> InsertSilenceCommand::plan(const int beforeBar, const int barCount) const
{
    if (deps_.session == nullptr || deps_.sampleRate == nullptr)
    {
        return std::nullopt;
    }
    return insert_silence::makePlan(beforeBar, barCount, deps_.session->getProjectMusicalTime(), deps_.sampleRate());
}

juce::String InsertSilenceCommand::describe(const int beforeBar, const int barCount)
{
    const juce::String bars = barCount == 1 ? "1 bar" : juce::String(barCount) + " bars";
    return "Insert " + bars + " before bar " + juce::String(beforeBar) + ". Existing bar " + juce::String(beforeBar)
           + " moves to bar " + juce::String(beforeBar + barCount) + ".";
}

juce::String InsertSilenceCommand::unavailableReason() const
{
    if (deps_.isBlocked != nullptr && deps_.isBlocked())
    {
        return "Insert silence is available when the transport is stopped (not while playing, recording or "
               "loading a project).";
    }
    return {};
}

InsertSilenceCommand::Result InsertSilenceCommand::run(const int beforeBar, const int barCount)
{
    if (unavailableReason().isNotEmpty())
    {
        return Result::blocked;
    }
    const std::optional<insert_silence::Plan> p = plan(beforeBar, barCount);
    if (!p.has_value() || deps_.session == nullptr || deps_.undo == nullptr)
    {
        return Result::invalidInput;
    }

    // Validate every owner before anything changes: a refusal halfway would only be undone by
    // the undo wrapper, so refuse up front when any position would leave the safe range.
    bool fits = true;
    forEachClipControllerRow(*deps_.session, deps_.clipControllerForTrack,
                             [&](TrackId, InstrumentTrackController& ctl) {
                                 fits = fits && !insert_silence::overflowsAfterInsert(ctl.latestClipEndSamples(), *p);
                             });
    if (!fits)
    {
        return Result::tooLong;
    }

    if (deps_.currentSelection != nullptr && deps_.noteSelectionForUndo != nullptr)
    {
        // Every event keeps its id (a split keeps the original id on its left part), so the
        // selection is the same on both sides of the step.
        ArrangementSelectionUndoSides sides;
        sides.before = deps_.currentSelection();
        sides.after = sides.before;
        deps_.noteSelectionForUndo(std::move(sides));
    }

    bool timelineRefused = false;
    const bool recorded = deps_.undo->executeUndoableArrangementEdit(
        kUndoLabel,
        [&]() -> bool {
            if (!deps_.session->applyInsertSilence(*p))
            {
                timelineRefused = true;
                return false;
            }
            bool ok = true;
            forEachClipControllerRow(*deps_.session, deps_.clipControllerForTrack,
                                     [&](TrackId, InstrumentTrackController& ctl) { ok = ctl.applyInsertSilence(*p) && ok; });
            return ok;
        },
        true);
    if (!recorded)
    {
        return timelineRefused ? Result::tooLong : Result::failed;
    }
    if (deps_.seekPlayhead != nullptr)
    {
        deps_.seekPlayhead(p->positionSamples);
    }
    if (deps_.refreshArrangementUi != nullptr)
    {
        deps_.refreshArrangementUi();
    }
    return Result::inserted;
}

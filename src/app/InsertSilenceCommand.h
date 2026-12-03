#pragma once

// =============================================================================
// InsertSilenceCommand — the production "Insert silence" command (message thread)
// =============================================================================
//
// ROLE IN THE ARCHITECTURE
//   Both entry points (ruler right-click and Edit > Insert silence...) open the same dialog, and
//   its Insert button calls `run` here; the focused tests call the same `run`. One plan
//   (`domain/InsertSilence.h`) is built and validated, then every owner of time-bound project data
//   maps it inside ONE "Insert silence" undo step (`UndoRedoCoordinator::
//   executeUndoableArrangementEdit`, which captures the timeline snapshot and the musical state of
//   every instrument / MIDI row first and restores both if anything refuses):
//     * the timeline (`Session::applyInsertSilence`): audio events on every track, the locators
//       and the stored extent, published as one snapshot;
//     * every Instrument and MIDI row's clip controller (`InstrumentTrackController::
//       applyInsertSilence`) — the same set of rows the musical undo snapshot covers, so Off,
//       muted and collapsed rows move too and undo covers exactly what changed.
//   The step is marked to restore its locators on undo / redo. After success the playhead moves
//   to the insert position (no zoom change) and the arrangement selection is kept (every event
//   keeps its id; a split's left part is the original event).
//
// WHAT IT DOES NOT DO
//   No audio is rendered, no plug-in is loaded (Off rows stay unloaded), no transport is stopped:
//   the command is refused while playing, recording, counting in or loading a project.
//   Read-ahead and proxies follow from the new published model by their existing paths.
// =============================================================================

#include "domain/InsertSilence.h"
#include "domain/SessionHistory.h"

#include <cstdint>
#include <functional>
#include <vector>

#include <juce_core/juce_core.h>

class Session;
class UndoRedoCoordinator;
class InstrumentTrackController;

class InsertSilenceCommand
{
public:
    struct Deps
    {
        Session* session = nullptr;
        UndoRedoCoordinator* undo = nullptr;
        /// The clip controller of an Instrument / MIDI row (nullptr when it has none).
        std::function<InstrumentTrackController*(TrackId)> clipControllerForTrack;
        /// True while the command must not run (playing, recording, count-in, project load).
        std::function<bool()> isBlocked;
        /// Arrangement sample rate (the rate the ruler and snap use).
        std::function<double()> sampleRate;
        /// Move the playhead (transport + UI clock).
        std::function<void(std::int64_t)> seekPlayhead;
        /// Current arrangement selection, kept as it is on both sides of the step.
        std::function<std::vector<ArrangementEventSelectionRef>()> currentSelection;
        std::function<void(ArrangementSelectionUndoSides)> noteSelectionForUndo;
        /// Refresh lanes, ruler, inspector and instrument rows after the model changed.
        std::function<void()> refreshArrangementUi;
    };

    enum class Result
    {
        inserted,
        blocked,
        invalidInput,
        tooLong,
        failed,
    };

    explicit InsertSilenceCommand(Deps deps) : deps_(std::move(deps)) {}

    /// The bar a sample lies inside (the dialog's suggestion from a ruler click or the playhead).
    [[nodiscard]] int barContaining(std::int64_t sample) const;
    /// The plan for the given input (nullopt when the input is invalid).
    [[nodiscard]] std::optional<insert_silence::Plan> plan(int beforeBar, int barCount) const;
    /// "Insert 4 bars before bar 17. Existing bar 17 moves to bar 21." (ASCII).
    [[nodiscard]] static juce::String describe(int beforeBar, int barCount);
    /// Why the command is unavailable right now ("" when it is available).
    [[nodiscard]] juce::String unavailableReason() const;

    /// Insert `barCount` bars before bar `beforeBar`: one undo step "Insert silence".
    Result run(int beforeBar, int barCount);

    static constexpr const char* kUndoLabel = "Insert silence";

private:
    Deps deps_;
};

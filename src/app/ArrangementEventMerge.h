#pragma once

// =============================================================================
// ArrangementEventMerge — the rules of "Merge events" (pure; no session, no UI, no files)
// =============================================================================
//
// ROLE IN THE ARCHITECTURE
//   The arrangement command "Merge events" replaces two or more selected events on ONE track with
//   one new event that spans from the earliest selected start to the latest selected end. This
//   header holds everything about that replacement that can be decided without touching the live
//   session: which selections are valid, the audio render of the new file, and the construction
//   of the merged MIDI clip. `ArrangementMergeCoordinator` (app layer) owns the command flow,
//   files, threads and undo.
//
// THE RULES
//   * Selection: at least two events, all on one track, one kind (audio or MIDI). An unselected
//     event on that track whose window overlaps the merged interval refuses the whole merge; one
//     that only touches an outer edge does not.
//   * Audio: the new file holds the CLIP-LEVEL result of the existing playback rule over the
//     merged interval — the front-most event wins where events overlap, each event contributes
//     only its trimmed window, scaled by its own event gain and linear fades, with exactly the
//     arithmetic of `playback_mix_helpers::applyEventAmplitudeToStereo`. Gaps are silence.
//     Track pre-gain, fader, pan, inserts, sends, buses and master are NOT baked. The merged
//     event plays the whole file at 0 dB with no fades.
//   * MIDI: the merged clip holds the AUDIBLE events of the selected clips as the render bake
//     sees them (`InstrumentTrackController::bakeLayeredClipEvents`): notes starting outside
//     their window are dropped, notes are cut at window ends and cover edges, a note resumed after
//     a cover is a new note, controller chase values at span starts and sustain releases at owned
//     ends become explicit points, and controller ramps become the stepped values the bake sends.
//     Positions stay in project time. The candidate is accepted only when the bake of the whole
//     track with the merged clip equals the bake before (`bakedEventsEquivalent`); a position that
//     cannot be expressed in the clip's tick grid, or different tempo / PPQ among the selected
//     clips, refuses the merge with a reason instead of changing the sound.
//
// THREADING
//   `renderMergedAudio` only reads its input (a copy of the lane, with immutable shared material)
//   and may run on a worker thread. Everything else runs on the message thread.
// =============================================================================

#include <juce_audio_basics/juce_audio_basics.h>

#include <atomic>
#include <cstdint>
#include <vector>

#include "domain/PlacedClip.h"
#include "domain/Track.h"
#include "instruments/InstrumentTrackController.h"
#include "ui/ArrangementGroupMove.h"

namespace arrangement_merge
{
    /// Where the selected events live and the interval the merged event will cover.
    struct MergeTarget
    {
        ArrangementEventKind kind = ArrangementEventKind::AudioClip;
        TrackId trackId = kInvalidTrackId;
        std::vector<std::uint64_t> eventIds;
        std::int64_t startSamples = 0;
        std::int64_t endExclusiveSamples = 0;
    };

    /// Result of a selection check. `reason` is a short phrase for a disabled menu item
    /// ("select two or more events") and empty when `ok`.
    struct SelectionCheck
    {
        bool ok = false;
        juce::String reason;
        MergeTarget target;
    };

    /// Shape only: at least two events, one track, one kind.
    [[nodiscard]] SelectionCheck checkSelectionShape(const std::vector<ArrangementEventId>& selection);

    /// Audio: every id must be an event of `track`; fills the merged interval and refuses when an
    /// unselected event of `track` overlaps it.
    [[nodiscard]] SelectionCheck checkAudioTarget(const Track& track, SelectionCheck shape);

    /// MIDI: every id must be a clip of the track's controller (`clipsBottomToTop` in stack
    /// order); fills the merged interval and refuses when an unselected clip overlaps it.
    [[nodiscard]] SelectionCheck checkMidiTarget(const std::vector<const InstrumentMidiClip*>& clipsBottomToTop,
                                                 SelectionCheck shape);

    /// Channel count of the merged file: 1 when every selected event's material is mono, else 2
    /// (playback uses channels 0 and 1 of wider material).
    [[nodiscard]] int mergedAudioChannelCount(const Track& track, const MergeTarget& target);

    /// Everything the audio render needs, copied so a worker thread can own it.
    struct AudioRenderInput
    {
        std::vector<PlacedClip> lane;      ///< the track's events in lane order (front-most first)
        std::int64_t startSamples = 0;
        std::int64_t endExclusiveSamples = 0;
        int numChannels = 2;
    };

    /// [Any thread] Clip-level render of `input.lane` over the merged interval (see THE RULES).
    /// Returns an empty buffer when `cancel` becomes true or the interval does not fit in memory.
    [[nodiscard]] juce::AudioBuffer<float> renderMergedAudio(const AudioRenderInput& input,
                                                             const std::atomic<bool>* cancel);

    /// The merged MIDI clip and where it goes in the stack.
    struct MidiMergeResult
    {
        bool ok = false;
        juce::String reason; ///< full sentence for the refusal message when !ok
        InstrumentMidiClip merged;
        /// Insert index in the stack after the selected clips are removed: the topmost selected
        /// clip's layer relative to the unselected clips.
        std::size_t insertIndexAfterRemoval = 0;
    };

    /// Build the merged clip from `clipsBottomToTop` (the whole track stack) and verify it against
    /// the bake with native channels and, when set, with the track's fixed MIDI output channel.
    [[nodiscard]] MidiMergeResult buildMergedMidiClip(const std::vector<const InstrumentMidiClip*>& clipsBottomToTop,
                                                      const MergeTarget& target,
                                                      double sampleRate,
                                                      int trackMidiOutputChannel);

    /// True when two bakes send the same MIDI: identical note segments (as a multiset) and, per
    /// controller / pitch-bend stream, identical values after collapsing events at one sample to
    /// the last and dropping repeats of the previous value (the realtime scheduler's own dedup).
    [[nodiscard]] bool bakedEventsEquivalent(const InstrumentTrackRenderSnapshot& a,
                                             const InstrumentTrackRenderSnapshot& b,
                                             juce::String& firstDifference);
} // namespace arrangement_merge

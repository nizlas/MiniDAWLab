#pragma once

// =============================================================================
// SessionSnapshot.h  —  immutable view of the session the audio thread is allowed to read
// =============================================================================
//
// ROLE IN THE ARCHITECTURE
//   `SessionSnapshot` is the **read-only** aggregate published across the message / audio
//   boundary. Phase 3: it holds an **ordered** list of **tracks** — each `Track` is its own
//   `PlacedClip` list on the same session timeline. Overlap is resolved **per track**; the
//   engine may **add** the audible result across tracks (see `PlaybackEngine`, `PHASE_PLAN`
//   Phase 3). The callback still only acquire-loads a `const` snapshot, never mutates.
//
// WHY IMMUTABLE
//   Unchanged: realtime code reads a single completed picture, no structural edits in the
//   callback, lock-free `shared_ptr` handoff.
//
// FACTORIES (see .cpp)
//   `withSingleEmptyTrack` — one lane, no clips (default session *shape* after clear / startup;
//     `trackName` is the new `Track`’s `getName()`).
//   `withTrackAdded` — append a new empty track (caller supplies `newTrackName` for the new lane).
//   `withClipAddedAsNewestOnTargetTrack` — prepend a clip on a given `TrackId` (newest in that
//     lane, index 0 of that track).
//   `withClipMoved` — move one `PlacedClip` in **its** track; committed end-state rule only among
//     clips on that track.
//   `withClipMovedToTrack` — move one `PlacedClip` to **another** track: remove from source lane,
//     insert as **index 0** (front-most) on the target; identity preserved. Not for same source
//     and target track — use `withClipMoved` in that case.
//   `withTrackReordered` — move one `Track` row in the session’s **track list** order; each track’s
//     `PlacedClip` list and `name_` are unchanged; audio summing is order-independent. No-op
//     if the track is not found or `destIndex` equals the current index.
//   `withTracks` — **load-only:** replace the session with a full pre-built track list (one publish).
//   `withMusicalTime` — replace project tempo/meter metadata only (`ProjectMusicalTime` on snapshot).
//   `withSinglePlacedClip` — transitional: one track, one clip.
//
// See also: `Track`, `PlacedClip`, `Session`, `PlaybackEngine`, `docs/ARCHITECTURE_PRINCIPLES.md`.
// =============================================================================

#include "domain/InsertSilence.h"
#include "domain/PlacedClip.h"
#include "domain/ProjectMusicalTime.h"
#include "domain/Track.h"

#include <memory>
#include <unordered_set>
#include <vector>

class AudioClip;

// ---------------------------------------------------------------------------
// SessionSnapshot — ordered `Track` list, const after construction
// ---------------------------------------------------------------------------
class SessionSnapshot
{
public:
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> createEmpty() noexcept;

    // [Message thread] One empty lane (e.g. default session and after clear) — *not* the same
    // object as `createEmpty()` (zero tracks); see `Session` usage.
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withSingleEmptyTrack(
        TrackId trackId, juce::String trackName) noexcept;

    // [Message thread] `newClipId` must be non-zero. Null material or invalid id defends to
    // `createEmpty()` in debug where noted in .cpp.
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withSinglePlacedClip(
        std::shared_ptr<const AudioClip> material,
        std::int64_t startSampleOnTimeline,
        PlacedClipId newClipId) noexcept;

    // [Message thread] `targetTrackId` is the lane receiving the new front-most clip. If
    // `previous` has no tracks, a single track with that id is created holding only the new clip.
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withClipAddedAsNewestOnTargetTrack(
        const SessionSnapshot& previous,
        PlacedClipId newClipId,
        std::shared_ptr<const AudioClip> material,
        std::int64_t startSampleOnTimeline,
        TrackId targetTrackId) noexcept;

    // Same as above but with explicit L / V for recorded takes (L often 0; V = visible window).
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withClipAddedAsNewestOnTargetTrack(
        const SessionSnapshot& previous,
        PlacedClipId newClipId,
        std::shared_ptr<const AudioClip> material,
        std::int64_t startSampleOnTimeline,
        TrackId targetTrackId,
        std::int64_t leftTrimSamples,
        std::int64_t visibleLengthSamples) noexcept;

    // Same + material window bounds (cycle takes sharing one WAV).
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withClipAddedAsNewestOnTargetTrack(
        const SessionSnapshot& previous,
        PlacedClipId newClipId,
        std::shared_ptr<const AudioClip> material,
        std::int64_t startSampleOnTimeline,
        TrackId targetTrackId,
        std::int64_t leftTrimSamples,
        std::int64_t visibleLengthSamples,
        std::int64_t materialWindowStartSamples,
        std::int64_t materialWindowEndExclusiveSamples) noexcept;

    // [Message thread] Append an empty track at the end. `newTrackId` must be non-zero and not
    // already present in `previous`.
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTrackAdded(
        const SessionSnapshot& previous,
        TrackId newTrackId,
        juce::String newTrackName) noexcept;

    /// Append an empty track at the end with explicit `kind` (`Audio`: timeline WAV lanes;
    /// `Instrument`: hosted instrument / MIDI lane). **Multiple** `Instrument` rows are normal;
    /// clip placement rules follow current product/steering (these lanes often stay waveform-empty).
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTrackAdded(
        const SessionSnapshot& previous,
        TrackId newTrackId,
        juce::String newTrackName,
        TrackKind kind) noexcept;

    /// [Message thread] Duplicate Track (single-row command): a copy of `sourceTrackId` inserted
    /// DIRECTLY BELOW the source with id `newTrackId` and name `newTrackName`. Every persisted row
    /// property is copied (kind, fader, pre-gain, pan, mute, Off, audio output, sends, MIDI output
    /// channel, MIDI To, audio input and live-MIDI input assignments); every placed clip is copied
    /// with a NEW id drawn from `firstNewClipId` upwards (`outClipIdsUsed` tells how many), sharing
    /// the immutable material (no PCM copy). Routing is left exactly as the source's: the copy
    /// feeds the same destinations, nothing points at the copy, so no cycle can arise; the normal
    /// repair pass still runs. Master rows are never duplicated (returns nullptr); unknown source or
    /// an id already present also returns nullptr.
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTrackDuplicated(
        const SessionSnapshot& previous,
        TrackId sourceTrackId,
        TrackId newTrackId,
        juce::String newTrackName,
        PlacedClipId firstNewClipId,
        int& outClipIdsUsed) noexcept;

    // [Message thread] Drops the `TrackId` row and all its `PlacedClip`s. Unknown id: same snapshot
    // pointer shape (tracks copied verbatim). Removing the last lane yields `createEmpty()`.
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTrackRemoved(
        const SessionSnapshot& previous,
        TrackId removedTrackId) noexcept;

    // [Message thread] Drops one `PlacedClip` on `trackId` only if `placedClipId` exists there.
    // Other tracks untouched; lane keeps name/off/muted/fader. Unknown lane or placement: no-op copy.
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withPlacedClipRemoved(
        const SessionSnapshot& previous,
        TrackId trackId,
        PlacedClipId placedClipId) noexcept;

    // [Message thread] Only affects the track that contains `movedId` — same committed-move policy
    // as pre-track `withClipMoved`, but overlap is computed only **within that track**.
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withClipMoved(
        const SessionSnapshot& previous,
        PlacedClipId movedId,
        std::int64_t newStartSampleOnTimeline) noexcept;

    // [Message thread] Remove `movedId` from its current track, insert that row at index 0 of
    // `targetTrackId` with timeline start `newStartSampleOnTimeline` (clamped in .cpp). Source and
    // target must be **different** tracks; if equal, the factory is a no-op (debug jassert).
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withClipMovedToTrack(
        const SessionSnapshot& previous,
        PlacedClipId movedId,
        std::int64_t newStartSampleOnTimeline,
        TrackId targetTrackId) noexcept;

    // [Message thread] Reorder tracks only: the track named by `movedTrackId` ends at `destIndex`
    // in the resulting vector, where `0 <= destIndex < getNumTracks()`. Defensive: same snapshot if
    // the id is not found, `destIndex` is out of range, or it equals the current index (no-op).
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTrackReordered(
        const SessionSnapshot& previous,
        TrackId movedTrackId,
        int destIndex) noexcept;

    // [Message thread] Right-edge **trim** (non-destructive window on material). Replaces the
    // `PlacedClip` with matching id; **does not** reorder the lane. Unknown id: debug jassert, same
    // snapshot. Split/cut use different factories.
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withClipRightEdgeTrimmed(
        const SessionSnapshot& previous,
        PlacedClipId id,
        std::int64_t newVisibleLengthSamples) noexcept;

    // [Message thread] Left-edge trim (non-destructive). Unknown id: debug jassert, same snapshot.
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withClipLeftEdgeTrimmed(
        const SessionSnapshot& previous,
        PlacedClipId id,
        std::int64_t newLeftTrimSamples) noexcept;

    /// [Message thread] Replace one placed clip's event gain (dB) and fade lengths. Fades are
    /// fitted to the clip's current audible length. Unknown id: debug jassert, same snapshot.
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withClipEventAmplitude(
        const SessionSnapshot& previous,
        PlacedClipId id,
        float gainDb,
        std::int64_t fadeInSamples,
        std::int64_t fadeOutSamples) noexcept;

    // [Message thread] Replace one `PlacedClip` with two adjacent clips (same material + window).
    // `splitSampleOnTimeline` must be strictly inside (start, start + visible); unknown `targetId`:
    // debug jassert, verbatim copy. `leftNewId` / `rightNewId` must be non-zero and distinct.
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withClipSplit(
        const SessionSnapshot& previous,
        PlacedClipId targetId,
        std::int64_t splitSampleOnTimeline,
        PlacedClipId leftNewId,
        PlacedClipId rightNewId) noexcept;

    // [Message thread] Insert silence (`domain/InsertSilence.h`): every audio placement on every
    // track (Off, muted and collapsed rows included) is mapped through the plan. A placement ending
    // at or before P stays; one starting at or after P moves by L (id, trim, gain, fades kept); one
    // crossing P is split there: the left part keeps the id, the right part gets `nextNewId++`, is
    // placed right after the left part in the layer order and continues at the next source sample
    // after P (same material and window; fades divided as the scissors do, gain copied). Locators at
    // or after P move by L (an unset right locator stays unset); a stored extent past P grows by L.
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withInsertSilence(
        const SessionSnapshot& previous,
        const insert_silence::Plan& plan,
        PlacedClipId& nextNewId) noexcept;

    // [Message thread] Replace one track's `channelFaderGain`; other tracks unchanged. Unknown id: no-op
    // snapshotcopy of `previous` (debug jassert).
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTrackChannelFaderGain(
        const SessionSnapshot& previous,
        TrackId trackId,
        float channelFaderGainLinear) noexcept;

    /// [Message thread] Replace one track's pre-gain (dB, sanitized to [-24,+24]); see `Track`.
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTrackPreGainDb(
        const SessionSnapshot& previous,
        TrackId trackId,
        float preGainDb) noexcept;

    /// [Message thread] Replace one track's audio input assignment (sanitized); see `Track`.
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTrackInputAssignment(
        const SessionSnapshot& previous,
        TrackId trackId,
        TrackInputAssignment assignment) noexcept;

    /// [Message thread] Replace one row's live MIDI input assignment (sanitized); see `Track`.
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTrackMidiInputAssignment(
        const SessionSnapshot& previous,
        TrackId trackId,
        TrackMidiInputAssignment assignment) noexcept;

    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTrackStereoPan(
        const SessionSnapshot& previous,
        TrackId trackId,
        float stereoPan) noexcept;

    /// True when a row present in both snapshots is Off in one and On in the other. Restoring
    /// `target` over `live` would then create or destroy that row's plug-ins (Power).
    [[nodiscard]] static bool anyTrackOffDiffers(const SessionSnapshot& live, const SessionSnapshot& target) noexcept;

    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTrackOff(
        const SessionSnapshot& previous,
        TrackId trackId,
        bool trackOff) noexcept;

    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTrackMuted(
        const SessionSnapshot& previous,
        TrackId trackId,
        bool trackMuted) noexcept;

    /// [Message thread] Sets which MIDI channel one row's own timeline MIDI is sent on:
    /// `kTrackMidiOutputChannelAny` to preserve each event's stored channel, or a fixed 1 … 16.
    /// Out-of-range values are repaired via `sanitizeTrackMidiOutputChannel`.
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTrackMidiOutputChannel(
        const SessionSnapshot& previous,
        TrackId trackId,
        int midiOutputChannel) noexcept;

    /// [Message thread] Sets a `Midi` row's **MIDI To** destination: `kInvalidTrackId` = None
    /// (silent, still editable) or the id of an existing `Instrument` row. Rejected (no-op copy)
    /// when `trackId` is not a `Midi` row or the destination is not an existing Instrument row.
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTrackMidiDestination(
        const SessionSnapshot& previous,
        TrackId trackId,
        TrackId destinationTrackId) noexcept;

    /// [Message thread] Rename one track row only (trimmed name). Unknown id or empty name after trim:
    /// no-op copy of `previous`. Same name after trim: no-op copy.
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTrackRenamed(
        const SessionSnapshot& previous,
        TrackId trackId,
        juce::String newName) noexcept;

    /// [Message thread] Set the user-facing display name of one placed clip (trimmed; project
    /// metadata only — the source audio file on disk is untouched). Unknown id, empty name after
    /// trim, or unchanged name: no-op copy of `previous`.
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withClipRenamed(
        const SessionSnapshot& previous,
        PlacedClipId clipId,
        juce::String newDisplayName) noexcept;

    /// [Message thread] Set main output routing for a non-Master row (`destTrackId` must be Group or Master).
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTrackRoutedOutputTo(
        const SessionSnapshot& previous,
        TrackId trackId,
        TrackId destTrackId) noexcept;

    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTrackSendInserted(
        const SessionSnapshot& previous,
        TrackId trackId,
        int uiSlotIndex,
        TrackId destTrackId,
        float amountLinear) noexcept;

    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTrackSendRemoved(
        const SessionSnapshot& previous,
        TrackId trackId,
        int uiSlotIndex) noexcept;

    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTrackSendDestination(
        const SessionSnapshot& previous,
        TrackId trackId,
        int uiSlotIndex,
        TrackId destTrackId) noexcept;

    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTrackSendAmount(
        const SessionSnapshot& previous,
        TrackId trackId,
        int uiSlotIndex,
        float amountLinear) noexcept;

    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTrackSendEnabled(
        const SessionSnapshot& previous,
        TrackId trackId,
        int uiSlotIndex,
        bool enabled) noexcept;

    /// [Message thread] Load/undo repair: exactly one `TrackKind::Master` row, last in `tracks`.
    /// Duplicate masters: keep canonical row (name `kMasterTrackDisplayName`, else last in order).
    /// Mis-tagged instrument lanes (`instrumentLaneIds`) demoted; missing master appended.
    static void ensureMasterTrackInvariant(
        std::vector<Track>& tracks,
        TrackId allocateMasterId = kInvalidTrackId,
        const std::unordered_set<TrackId>* instrumentLaneIds = nullptr) noexcept;

    /// [Message thread] Re-publish `previous` with master invariant applied (e.g. undo restore).
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> ensuringMasterInvariant(
        const SessionSnapshot& previous) noexcept;

    // [Message thread] **Load-only:** publish a full pre-built track list in one step (e.g. project
    // open). Does not add clips incrementally. `tracks` must be non-empty. Stored arrangement extent
    // is 0 (use `withTracks` overload for v3 load).
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTracks(
        std::vector<Track> tracks) noexcept;

    // [Message thread] **Load-only:** like `withTracks` but sets persisted `arrangementExtentSamples`
    // (0 = as-if absent; `getArrangementExtentSamples` still floored by derived content end).
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTracks(
        std::vector<Track> tracks,
        std::int64_t arrangementExtentSamples) noexcept;

    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withTracks(
        std::vector<Track> tracks,
        std::int64_t arrangementExtentSamples,
        std::int64_t leftLocatorSamples,
        std::int64_t rightLocatorSamples,
        ProjectMusicalTime projectMusicalTime = {},
        const std::unordered_set<TrackId>* instrumentLaneIdsForMasterRepair = nullptr) noexcept;

    /// [Message thread] Replace sanitized `ProjectMusicalTime` only; tracks/clips/locators unchanged.
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withMusicalTime(
        const SessionSnapshot& previous,
        ProjectMusicalTime musicalTime) noexcept;

    // [Message thread] Same tracks, new **stored** arrangement extent (e.g. `Session::setArrangementExtentSamples`).
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withArrangementExtent(
        const SessionSnapshot& previous,
        std::int64_t newArrangementExtentSamples) noexcept;

    /// [Message thread] Timeline left/right locators (`right == 0` = right locator unset sentinel).
    [[nodiscard]] static std::shared_ptr<const SessionSnapshot> withLocators(
        const SessionSnapshot& previous,
        std::int64_t leftLocatorSamples,
        std::int64_t rightLocatorSamples) noexcept;

    [[nodiscard]] bool isEmpty() const noexcept;
    [[nodiscard]] int getNumTracks() const noexcept
    {
        return static_cast<int>(tracks_.size());
    }
    // Bounds-checked; no cross-track "global index" — use a track and then clip index in that track.
    [[nodiscard]] const Track& getTrack(int index) const;
    // -1 if not found.
    [[nodiscard]] int findTrackIndexById(TrackId id) const noexcept;

    /// Index of the canonical `TrackKind::Master` row (last master in timeline order), or -1.
    [[nodiscard]] int findCanonicalMasterTrackIndex() const noexcept;

    /// Id of the canonical master output bus row, or `kInvalidTrackId` when absent.
    [[nodiscard]] TrackId findCanonicalMasterTrackId() const noexcept;

    [[nodiscard]] std::int64_t getDerivedTimelineLengthSamples() const noexcept;

    // Where **clips** end on the session timeline; independent of the navigable / playable extent.
    // Same as the historical “logical timeline length” used before arrangement extent.
    // Stored arrangement may be 0: effective = max(stored, content end).
    [[nodiscard]] std::int64_t getArrangementExtentSamples() const noexcept;

    // Raw persisted value (message-thread use for `Session::setArrangementExtentSamples` monotonic
    // rule; audio should use `getArrangementExtentSamples()`).
    [[nodiscard]] std::int64_t getStoredArrangementExtentSamples() const noexcept
    {
        return arrangementExtentSamples_;
    }

    [[nodiscard]] std::int64_t getLeftLocatorSamples() const noexcept { return leftLocatorSamples_; }
    [[nodiscard]] std::int64_t getRightLocatorSamples() const noexcept { return rightLocatorSamples_; }

    [[nodiscard]] ProjectMusicalTime getProjectMusicalTime() const noexcept { return projectMusicalTime_; }

private:
    explicit SessionSnapshot(std::vector<Track> tracks,
                             std::int64_t arrangementExtentSamples,
                             std::int64_t leftLocatorSamples,
                             std::int64_t rightLocatorSamples,
                             ProjectMusicalTime projectMusicalTime = {}) noexcept;

    std::vector<Track> tracks_;
    std::int64_t arrangementExtentSamples_ = 0;
    std::int64_t leftLocatorSamples_ = 0;
    std::int64_t rightLocatorSamples_ = 0;
    ProjectMusicalTime projectMusicalTime_;
};

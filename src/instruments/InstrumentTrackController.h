#pragma once

// =============================================================================
// InstrumentTrackController — experimental instrument track + runtime MIDI clips (I3b)
// =============================================================================
//
// Message-thread only. Holds MIDI clip state + render snapshots for **one** timeline `TrackId`
// (paired with that lane’s `ExperimentalInstrumentHost`). Many instrument lanes ⇒ many controllers.
// Project persistence: experimental `experimentalInstrumentTracks[]` payloads, v11+ conventions.
// `instrumentLoaded_`: whether **this** lane’s paired host currently has an instrument loaded—not a global singleton flag.
//
// CLIP STACK (layer order). `clips_` is the one persistent z-order of this track's MIDI clips:
// index 0 = bottom, last = topmost. The lane paints bottom→top and hit-tests top→bottom, a new
// recorded take or paste is appended (topmost), save / load / musical undo round-trip the order
// positionally, and the render bake resolves overlaps with it (topmost clip owns its whole window;
// see `MidiLayeredRenderBake.h`). A moved clip that ends up free of overlap is promoted to the top
// (the audio lanes' committed-move rule); a move that still overlaps keeps its layer. Selection,
// focus and the MIDI editor never reorder the stack.
//
// =============================================================================

#include "domain/InsertSilence.h"
#include "instruments/MidiLayeredRenderBake.h"
#include "io/ProjectFile.h"
#include "io/ProxyMetadataCheckpoint.h"
#include "ui/experimental/ExperimentalMidiPattern.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <juce_events/juce_events.h>

class ExperimentalInstrumentHost; // IWYU: full type in .cpp for autoload + I3e transport MIDI
class Session;

using InstrumentMidiClipId = std::uint64_t;

struct InstrumentMidiClip
{
    InstrumentMidiClipId id = 0;
    juce::String name { "MIDI 1" };
    ExperimentalMidiPattern pattern;
    /// Session-timeline anchor (samples). I3d1: piano roll + lane use absolute samples.
    std::int64_t startSamples = 0;
    /// Sample where `timelineNotes` tick 0 sits on the session timeline (non-negative).
    /// Matches `startSamples` until left trim moves the visible edge; outward left trim may place
    /// `startSamples` earlier than this anchor (empty lead-in before tick zero).
    std::int64_t timelineAnchorSamples = 0;
    /// Locked pattern span in samples (explicit; user trim deferred). Recomputed only on clip create
    /// or load when missing/zero — **not** on BPM-only edits.
    std::int64_t lengthSamples = 0;
    /// Legacy fractional lane layout when main timeline mapping is unavailable (fallback).
    int laneStartFractionPermille = 0;
    int laneEndFractionPermille = 250;

    /// MIDI piano-roll UI viewport (message thread). `midiRollSamplesPerPixel <= 0` = never set / use default seed.
    std::int64_t midiRollVisibleStartSamples = 0;
    double midiRollSamplesPerPixel = 0.0;
    bool midiRollFollowEnabled = true;
};

/// I3e: immutable copy of all experimental-clip MIDI for the audio thread (no raw `clips_` access).
/// I3f+: `midiChannel` is 1‑based (Groove Agent + standard MIDI numbering).
struct InstrumentNoteRenderEvent
{
    std::int64_t absSample = 0;
    /// Timeline notes: absolute sample for note-off. **0** means use `InstrumentTrackRenderSnapshot::gateSamples`
    /// after `absSample` (step grid / legacy).
    std::int64_t noteOffAbsSample = 0;
    std::uint8_t midiNote = 60;
    std::uint8_t velocity = 100;
    /// Release velocity sent with the scheduled note-off (0 … 127; default 64).
    std::uint8_t offVelocity = 64;
    std::uint8_t midiChannel = 1;
};

/// One clip's window under the layering rule (`MidiLayeredRenderBake.h`): the clip's audible
/// spans are its window minus the windows of the clips above it in the stack. Diagnostics /
/// bookkeeping only — the audio thread walks `InstrumentTrackRenderSnapshot::notes`.
struct InstrumentClipRenderPlan
{
    std::int64_t startSamples = 0;
    std::int64_t endSamplesExclusive = 0;
    std::vector<midi_layer_bake::SampleSpan> audibleSpans;
    /// Note segments this clip contributed to the merged note list.
    int noteSegments = 0;
};

/// Stage D: one baked, discrete controller change. Like notes, the **effective** channel is
/// already applied at publish time, so the audio thread never consults the session.
struct InstrumentCcRenderEvent
{
    std::int64_t absSample = 0;
    std::uint8_t controller = 0;
    std::uint8_t value = 0;
};

/// All controller changes of one (controller, effective channel) stream, merged across every
/// clip of the track and sorted by `absSample` (same-sample events keep publish order; the last
/// delivered value wins — documented deterministic rule). Streams live at snapshot scope, not
/// clip scope, because MIDI CC state is sticky: a clip that ended long before the playhead still
/// defines the current chased value.
struct InstrumentCcRenderStream
{
    std::uint8_t controller = 0;
    std::uint8_t midiChannel = 1;
    std::vector<InstrumentCcRenderEvent> events;
};

/// Live-recording slice: one baked 14-bit pitch-bend change (effective channel applied at
/// publish time, like CC). `value` is the raw wheel position 0 … 16383.
struct InstrumentPitchBendRenderEvent
{
    std::int64_t absSample = 0;
    int value = 8192;
};

/// All pitch-bend changes of one effective channel, merged across the track's clips and sorted
/// by `absSample` (same stickiness and chase rules as `InstrumentCcRenderStream`).
struct InstrumentPitchBendRenderStream
{
    std::uint8_t midiChannel = 1;
    std::vector<InstrumentPitchBendRenderEvent> events;
};

struct InstrumentTrackRenderSnapshot
{
    std::uint32_t revision = 0;
    bool playbackEnabled = false;
    /// `playbackEnabled` without the stored-mute term (`trackActive_ && powerOn_`). Consumed only
    /// when solo FORCES this lane audible (`solo_mute_view::trackForcedAudibleBySolo`): an
    /// explicitly soloed but base-muted lane must schedule its MIDI (spec §2) while the stored
    /// mute flag stays untouched. Off/power still wins in both variants.
    bool playbackEnabledIgnoringMute = false;
    /// Resolved copy of the owning row's `Track::getMidiOutputChannel()`, for diagnostics only:
    /// the remap it describes is already applied to every `InstrumentNoteRenderEvent::midiChannel`
    /// below, so the audio thread never has to consult it.
    int midiChannel = kTrackMidiOutputChannelAny;
    int gateSamples = 4800;
    /// Clip windows in STACK order (stored order, last = topmost) with their audible spans.
    std::vector<InstrumentClipRenderPlan> clips;
    /// Every audible note segment of the track, merged across clips and stable-sorted by
    /// `absSample` (equal samples keep stack order, then stored note order — ORD-1). Segments
    /// are already cut to the clips' audible spans, so the scheduler never consults windows.
    std::vector<InstrumentNoteRenderEvent> notes;
    /// Stage D: precomputed CC automation, one stream per (controller, effective channel).
    /// Bounded event lists (one event per crossed integer value inside Linear segments).
    std::vector<InstrumentCcRenderStream> ccStreams;
    /// Pitch bend per effective channel (hold semantics; recorded wheel data verbatim).
    std::vector<InstrumentPitchBendRenderStream> pitchBendStreams;
};

/// Tracks whether a MIDI editor drum-row label came from the user vs plugin discovery (`mergeAutoPluginDrumLabels`).
enum class DrumLabelSource
{
    manual,
    autoPlugin
};

/// One visible drum label + its source (what `getEffectiveDrumLabel` returns).
/// Per-note storage is layered: manual and autoPlugin may both exist internally; manual shadows autoPlugin until cleared.
struct InstrumentTrackDrumLabel
{
    juce::String name;
    DrumLabelSource source = DrumLabelSource::manual;
};

class InstrumentTrackController : public juce::ChangeBroadcaster
{
public:
    /// `hostOrNull == nullptr` builds a **plugin-less MIDI content controller** (Phase B
    /// `TrackKind::Midi` lanes): clips, selection, musical undo, render snapshots and RT MIDI
    /// scheduling all work; every plugin/host-dependent member is a safe no-op. A non-null host
    /// pairs the controller with one instrument lane exactly as before.
    explicit InstrumentTrackController(ExperimentalInstrumentHost* hostOrNull) noexcept;

    /// True when this controller is paired with an `ExperimentalInstrumentHost` (instrument lane).
    /// False for plugin-less `TrackKind::Midi` content controllers.
    [[nodiscard]] bool hasPairedInstrumentHost() const noexcept { return host_ != nullptr; }

    void setSession(Session* session) noexcept { session_ = session; }

    /// Timeline `TrackId` of **`this` controller's** `TrackKind::Instrument` lane (session snapshot order).
    /// `kInvalidTrackId` when this controller row is inactive / unbound.
    [[nodiscard]] TrackId getExperimentalInstrumentDomainTrackId() const noexcept
    {
        return experimentalDomainTrackId_;
    }

    /// Instrument track row exists (Add Instrument Track succeeded).
    [[nodiscard]] bool hasInstrumentTrack() const noexcept { return trackActive_; }

    /// Alias for older call sites.
    [[nodiscard]] bool hasInstrumentTrackShell() const noexcept { return trackActive_; }

    /// True when **`this` controller's** paired host reports a Groove Agent–class instrument (by name heuristic).
    [[nodiscard]] bool isInstrumentLoaded() const noexcept { return instrumentLoaded_; }

    /// Binds runtime clips + mute/power shell state to an existing `TrackKind::Instrument` row (`sessionInstrumentTrackId`).
    /// Caller must publish the session instrument shell first (`Session::appendExperimentalInstrumentShellTrack`).
    [[nodiscard]] bool bootstrapGrooveAgentShellForSessionTrack(TrackId sessionInstrumentTrackId) noexcept;

    /// HALion Sonic instrument lane: same session shell as Groove; no kit name; `instrumentKind` HALionSonic.
    [[nodiscard]] bool bootstrapHalionSonicShellForSessionTrack(TrackId sessionInstrumentTrackId) noexcept;

    /// Generic catalog VST3 instrument lane (`instrumentKind` GenericVst3).
    [[nodiscard]] bool bootstrapGenericCatalogInstrumentShellForSessionTrack(
        TrackId sessionInstrumentTrackId) noexcept;

    /// Plugin-less `TrackKind::Midi` content lane (`instrumentKind` MidiContent). Requires a
    /// controller constructed **without** a host and an existing `Midi` session row.
    [[nodiscard]] bool bootstrapMidiContentShellForSessionTrack(TrackId sessionMidiTrackId) noexcept;

    [[nodiscard]] bool isGenericCatalogInstrument() const noexcept
    {
        return experimentalInstrumentKind_ == "GenericVst3";
    }

    /// Legacy path: asks `Session` to append one instrument shell, then binds this controller row.
    /// Prefer `bootstrapGrooveAgentShellForSessionTrack` when naming / ordering is orchestrated externally.
    [[nodiscard]] bool tryAddGrooveAgentInstrumentTrackShell();

    /// Refresh instrumentLoaded_ from host. Never deletes the track or clips.
    void syncShellWithHostState();

    /// Legacy lane-header hooks: display name is **`Track::getName()`** from the session (`InstrumentTimelineRowCoordinator`).
    /// These return empty; subtitles are unused.
    [[nodiscard]] juce::String getLaneHeaderTitle() const;
    [[nodiscard]] juce::String getLaneHeaderSubtitle() const;
    /// Empty when `getLaneHeaderTitle()` is empty; otherwise legacy two-line concatenation.
    [[nodiscard]] juce::String getLaneHeaderText() const;

    /// Experimental lane header **Power** (on = processed); default on when the track shell exists.
    [[nodiscard]] bool isPowerOn() const noexcept { return powerOn_; }
    void setPowerOn(bool on) noexcept;
    /// [Message thread] Follow the session's Off flag without writing it (undo or a snapshot
    /// restore changed it). Republishes the render snapshot when the mirror changes.
    void syncPowerMirrorFromSession() noexcept;

    // --- Track Off (Power): the Primary plug-in is unloaded --------------------------------------
    // While the track is Off the host holds no plug-in. The controller keeps the plug-in fields of
    // the instrument project block (kind, path, descriptor, version, state blob, loaded-on-save)
    // as a **retained Primary row**. Every block it builds while the host has no instrument
    // carries those fields, so Save, autosave, Duplicate and undo keep the exact state.

    /// [Message thread] Capture the live Primary into the retained row (fresh state blob). False
    /// when nothing is loaded, or the capture came back empty (then nothing is retained and the
    /// caller must not unload: the state only lives in the plug-in).
    bool captureRetainedPrimaryRowForUnload();
    [[nodiscard]] bool hasRetainedPrimaryRow() const noexcept { return retainedPrimaryRow_.has_value(); }
    /// True when the retained row names a plug-in to load (not an empty instrument shell).
    [[nodiscard]] bool retainedPrimaryRowNeedsLoad() const noexcept;
    /// [Message thread] Arm the project-autoload fields from the retained row and run the
    /// matching autoload on `host`, even though the session row is still Off. The retained row
    /// is dropped when the plug-in loaded; otherwise it stays for saving and `outWarning` says
    /// why. Returns true when the host holds an instrument afterwards.
    bool reloadPrimaryFromRetainedRow(ExperimentalInstrumentHost& host, juce::String& outWarning);

    /// Experimental lane header **Mute**; default off when the track shell exists.
    [[nodiscard]] bool isMuted() const noexcept { return muted_; }
    void setMuted(bool muted) noexcept;

    /// [Message thread] Re-reads this row's MIDI output channel from the session and republishes the
    /// render snapshot, so already-placed notes move to the new channel. Call after
    /// `Session::setTrackMidiOutputChannel` (the channel itself lives on `Track`, not here).
    void refreshMidiOutputChannelFromSession();

    /// UI-only "active row" highlight (mutex with audio header selection in `TransportControlsContent`).
    /// `TrackHeaderView` reads this to render the slate-blue active variant.
    [[nodiscard]] bool isActive() const noexcept { return isActive_; }
    void setActive(bool active) noexcept;

    /// Persisted project DTO kind (`GrooveAgentSE` / `HALionSonic`). Message thread; UI/editor only.
    [[nodiscard]] const juce::String& getExperimentalInstrumentKind() const noexcept
    {
        return experimentalInstrumentKind_;
    }

    /// Clips in STACK order (index 0 = bottom, last = topmost; see the header comment).
    [[nodiscard]] const std::vector<std::unique_ptr<InstrumentMidiClip>>& getClips() const noexcept
    {
        return clips_;
    }

    /// [Message thread] Live-MIDI take in progress on THIS source row: while set, the track's own
    /// clips are not scheduled (pending note-offs still complete), so earlier takes never double
    /// what the player performs live. Other rows — including other MIDI rows routed to the same
    /// instrument — are untouched. Set by the live-MIDI coordinator at take begin, cleared at
    /// commit / abort; never persisted, never part of the render snapshot.
    void setTransportClipsSuppressedForRecording(const bool suppressed) noexcept
    {
        rtSuppressTransportClipsForRecording_.store(suppressed, std::memory_order_release);
    }
    [[nodiscard]] bool isTransportClipsSuppressedForRecording() const noexcept
    {
        return rtSuppressTransportClipsForRecording_.load(std::memory_order_acquire);
    }

    [[nodiscard]] InstrumentMidiClip* getClipById(InstrumentMidiClipId id) noexcept;
    [[nodiscard]] const InstrumentMidiClip* getClipById(InstrumentMidiClipId id) const noexcept;

    /// t in [0,1] along the event lane (excluding header).
    [[nodiscard]] InstrumentMidiClip* findClipAtLaneFraction(float t) noexcept;

    /// Active / keyboard-focused MIDI clip on this lane (`selectedClipIds_.back()`, or 0 when none).
    [[nodiscard]] InstrumentMidiClipId getSelectedClipId() const noexcept;

    /// Compatibility shim — replaces selection with a single clip, or clears when `id == 0`.
    void setSelectedClipId(InstrumentMidiClipId id) noexcept;

    [[nodiscard]] const std::vector<InstrumentMidiClipId>& getSelectedClipIds() const noexcept
    {
        return selectedClipIds_;
    }

    [[nodiscard]] bool isClipSelected(InstrumentMidiClipId id) const noexcept;

    void setSelectedClipIdsExclusive(InstrumentMidiClipId activeClipId) noexcept;
    void addClipToSelection(InstrumentMidiClipId id) noexcept;
    void toggleClipSelection(InstrumentMidiClipId id) noexcept;

    /// Reorders selection only if `id` is already selected (otherwise no-op).
    void setActiveSelectedClipId(InstrumentMidiClipId id) noexcept;

    void clearClipSelection() noexcept;

    [[nodiscard]] const juce::String& getRequiredKitName() const noexcept { return requiredKitName_; }
    void setRequiredKitName(juce::String name) noexcept;

    /// MIDI channel for `AudioPluginInstance::getNameForMidiNoteNumber` (1-based). Defaults to 10 (GM drums);
    /// when `contextClip` has timeline notes and they share a single channel, that channel is used.
    [[nodiscard]] int pluginNoteNameQueryChannel(const InstrumentMidiClip* contextClip = nullptr) const noexcept;

    /// User drum-row label overrides (shim → `setDrumLabelManual` / manual layer only). MIDI note 0–127 only.
    /// Empty string erases the manual label only (`autoPlugin` may still appear via `getEffectiveDrumLabel`).
    [[nodiscard]] juce::String getDrumNoteUserOverride(int midiNote) const noexcept;
    void setDrumNoteUserOverride(int midiNote, juce::String displayName) noexcept;

    /// Manual drum label for `midiNote` (0–127). Non-empty replaces manual; empty erases manual and reveals any
    /// `autoPlugin` label for that note. Does not mutate `autoPlugin` entries except via `mergeAutoPluginDrumLabels`.
    void setDrumLabelManual(int midiNote, juce::String name) noexcept;

    /// Merge discovered names from the live plugin instance (future). Does not overwrite manual labels, does not
    /// erase existing autoPlugin rows for notes absent from `discovered`, ignores empty discovered names.
    /// `pluginIdentifier` is accepted for forward use; not persisted in this slice.
    void mergeAutoPluginDrumLabels(const std::map<int, juce::String>& discovered,
                                   const juce::String& pluginIdentifier);

    /// Effective label for Drum Names UI: manual if set, else autoPlugin if set; `std::nullopt` if neither.
    [[nodiscard]] std::optional<std::pair<juce::String, DrumLabelSource>> getEffectiveDrumLabel(int midiNote) const;

    /// True when at least one note has an effective drum label (manual or plugin-discovered). Used by the
    /// MIDI editor to default its rows to Drum Names when readable names exist (e.g. a Groove Agent kit).
    [[nodiscard]] bool hasAnyEffectiveDrumLabels() const noexcept;

    /// When this track has no drum labels yet but the host holds a loaded instrument, ask the host to
    /// re-probe plugin drum names (kit may have been picked after the last probe). Rate-limited to one
    /// request per 2 s; results arrive via `mergeAutoPluginDrumLabels` → change message. Message thread.
    void requestPluginDrumNameProbeIfUnlabeled() noexcept;

    /// One enabled row for `experimentalInstrumentTracks` when `hasInstrumentTrack()`.
    [[nodiscard]] ProjectFileExperimentalInstrumentTrackV1 buildExperimentalInstrumentProjectBlock() const;

    /// I3i: Musical-only undo snapshot (no plugin path, state blob, or autoload hints). Empty when
    /// no instrument track exists.
    [[nodiscard]] std::vector<ProjectFileExperimentalInstrumentTrackV1>
    buildExperimentalInstrumentMusicalUndoBlock() const;

    /// I3i: Replace clips + patterns + musical timing from a musical undo/rest **without** touching
    /// the loaded instrument plugin or project-load autoload state.
    void applyExperimentalInstrumentMusicalUndoBlock(
        const std::vector<ProjectFileExperimentalInstrumentTrackV1>& tracks);

    /// Replace in-memory track + clips from project (message thread). Clears track when `tracks` empty
    /// or no enabled GrooveAgentSE row (**first** GA row wins — retained for callers that pass a sliced vector).
    void restoreExperimentalInstrumentFromProject(
        const std::vector<ProjectFileExperimentalInstrumentTrackV1>& tracks,
        const std::vector<ProjectFileTrackV1>* persistedSerializedTrackRowsForBind = nullptr);

    /// Restore a **single** `experimentalInstrumentTracks[]` row onto **this** controller instance.
    void restoreExperimentalInstrumentSingleProjectRow(
        const ProjectFileExperimentalInstrumentTrackV1& row,
        const std::vector<ProjectFileTrackV1>* persistedSerializedTrackRowsForBind);
    /// [Message thread] True when serialized experimental payload carries an enabled Groove Agent lane.
    [[nodiscard]] static bool serializedProjectUsesEnabledGrooveAgentRow(
        const std::vector<ProjectFileExperimentalInstrumentTrackV1>& tracks) noexcept;

    /// Resolve which persisted `tracks[]` row should bind **one** `experimentalInstrumentTracks[]` payload
    /// — **before** `Session::applyLoadedProjectModel` (no live snapshot yet). Uses serialized rows +
    /// optional live `session` validation when reloading (pass `nullptr` pre-load).
    [[nodiscard]] static TrackId peekExperimentalInstrumentBindLaneId(
        Session* sessionNullable,
        const std::vector<ProjectFileExperimentalInstrumentTrackV1>& payloads,
        const std::vector<ProjectFileTrackV1>& persistedTracks) noexcept;

    /// Resolve `dto.trackId` against the persisted track list and (when non-null) the live snapshot.
    [[nodiscard]] static TrackId resolveExperimentalInstrumentLaneIdFromProjectFields(
        Session* sessionNullable,
        TrackId dtoTrackField,
        const std::vector<ProjectFileTrackV1>* persistedSerializedTracksMaybe) noexcept;

    /// After `loadProjectFromFile`, attempts cache load + optional Windows path repair + host load.
    void runPendingGrooveAgentProjectAutoload(ExperimentalInstrumentHost& host, juce::String& outWarning);

    /// HALion Sonic project restore path (peer to Groove).
    void runPendingHalionSonicProjectAutoload(ExperimentalInstrumentHost& host, juce::String& outWarning);

    /// Generic catalog VST3 project restore (descriptor + catalog repair; no plugin binary state).
    void runPendingGenericVst3ProjectAutoload(ExperimentalInstrumentHost& host, juce::String& outWarning);

    /// [Message thread, project load] Shared tail of every autoload path above once the project's
    /// saved plug-in state blob was restored into `host`'s Primary (§9.4.2 "persisted pairing
    /// restores load-time validity by construction"): the live semantic revision is raised to the
    /// revision the last Save stamped next to that blob (`proxyMetadata_.primaryStateRevisionAtSave`),
    /// so a generation rendered at that revision reads Current again after a reopen — and only
    /// then (a Save after a later sound edit stamps a higher revision ⇒ the generation stays
    /// Stale; no stamp ⇒ nothing is assumed). Also records the in-session revision of the loaded
    /// blob for the first-generation pairing proof (`savedPrimaryBlob_`).
    void adoptSavedStatePairingAfterLoadRestore(ExperimentalInstrumentHost& host) noexcept;

    /// Timeline interpretation rate for **musical** length derivation and tick→sample baking
    /// (message thread). Does not rescale clips. TLD-1: when the session holds a persisted
    /// timeline reference rate, that reference is authoritative and the passed (device) rate is
    /// only a fallback — see the definition for the full contract.
    void setTimelineSampleRate(double sampleRate) noexcept;

    /// Same rate as set by `setTimelineSampleRate` (arrangement note-preview tick->sample mapping).
    [[nodiscard]] double getTimelineSampleRate() const noexcept { return timelineSampleRate_; }

    // --- v20 proxy/identity persistence (P1B; steering §12.2) — message thread only --------------
    /// Persisted plugin version (F1v): loaded value, refreshed from the live plugin at save.
    [[nodiscard]] juce::String getPersistedPluginVersion() const noexcept { return persistedPluginVersion_; }
    /// Published Primary proxy metadata; `nullptr` when the destination has no proxy.
    [[nodiscard]] const ProjectFileProxyMetadataV20* getProxyMetadata() const noexcept
    {
        return hasProxyMetadata_ ? &proxyMetadata_ : nullptr;
    }
    /// Per-destination proxy update mode ("auto" | "onSave" | "manual" | "off", steering §18.1).
    [[nodiscard]] juce::String getProxyUpdateMode() const noexcept { return proxyUpdateMode_; }

    /// [Message thread] P1H mode change (UI): persisted project state — the CALLER marks the
    /// project dirty on a true return (§18.3: dirties the project, never part of musical undo;
    /// the undo DTO strips it, see stripExperimentalInstrumentTrackPluginFieldsForUndo).
    /// Unrecognized values repair to "manual" like the project reader. Returns true when changed.
    bool setProxyUpdateModeFromUi(const juce::String& mode) noexcept
    {
        const juce::String valid = (mode == "auto" || mode == "onSave" || mode == "off")
                                       ? mode
                                       : juce::String("manual");
        if (valid == proxyUpdateMode_)
        {
            return false;
        }
        proxyUpdateMode_ = valid;
        return true;
    }

    // --- v21 Secondary instrument (P2; steering §17, PID-008/PID-009) — message thread only ------
    // Completely independent of the Primary fields: selecting/replacing/removing a Secondary
    // never touches the Primary descriptor/state, the proxy metadata, or the Primary semantic
    // revision. Configuration state, not musical state: callers mark the project dirty on a true
    // return; the musical-undo DTO strips these fields.
    [[nodiscard]] bool hasSecondaryInstrument() const noexcept { return hasSecondary_; }
    [[nodiscard]] const ProjectFileGenericVst3DescriptorV1& getSecondaryDescriptor() const noexcept
    {
        return secondaryDescriptor_;
    }
    [[nodiscard]] juce::String getSecondaryPluginBundlePath() const noexcept
    {
        return secondaryPluginBundlePath_;
    }
    [[nodiscard]] juce::String getSecondaryPluginStateBase64() const noexcept
    {
        return secondaryPluginStateBase64_;
    }
    /// 0 = Preserve channels (default); 1..16 = force Secondary-delivered channel messages.
    [[nodiscard]] int getSecondaryForcedMidiChannel() const noexcept
    {
        return secondaryForcedMidiChannel_;
    }

    /// Select or replace the Secondary. A changed identity clears the stored Secondary state
    /// blob (it belonged to the previous plugin). Returns true when anything changed.
    bool setSecondaryInstrumentFromUi(const ProjectFileGenericVst3DescriptorV1& descriptor,
                                      const juce::String& bundlePath) noexcept
    {
        const bool sameIdentity
            = hasSecondary_
              && secondaryDescriptor_.fileOrIdentifier == descriptor.fileOrIdentifier
              && secondaryDescriptor_.uniqueId == descriptor.uniqueId
              && secondaryDescriptor_.name == descriptor.name;
        if (sameIdentity && secondaryPluginBundlePath_ == bundlePath)
        {
            return false;
        }
        if (!sameIdentity)
        {
            secondaryPluginStateBase64_.clear();
        }
        hasSecondary_ = true;
        secondaryDescriptor_ = descriptor;
        secondaryPluginBundlePath_ = bundlePath;
        return true;
    }

    /// Remove the Secondary entirely (descriptor, state, mapping). Returns true when changed.
    bool clearSecondaryInstrumentFromUi() noexcept
    {
        if (!hasSecondary_)
        {
            return false;
        }
        hasSecondary_ = false;
        secondaryDescriptor_ = {};
        secondaryPluginBundlePath_.clear();
        secondaryPluginStateBase64_.clear();
        secondaryForcedMidiChannel_ = 0;
        return true;
    }

    /// Channel mapping for Secondary delivery only (0 = Preserve; 1..16 = Force channel N).
    /// Out-of-range repairs to Preserve. Returns true when changed.
    bool setSecondaryForcedMidiChannelFromUi(const int channel) noexcept
    {
        const int valid = (channel >= 1 && channel <= 16) ? channel : 0;
        if (valid == secondaryForcedMidiChannel_)
        {
            return false;
        }
        secondaryForcedMidiChannel_ = valid;
        return true;
    }

    /// [Message thread] Runtime write-back after a successful Secondary load (advisory local
    /// hint only — not a configuration edit; never dirties by itself).
    void noteSecondaryResolvedBundlePath(const juce::String& bundlePath) noexcept
    {
        secondaryPluginBundlePath_ = bundlePath;
    }

    /// [Message thread] Fresh Secondary state capture seam for the save DTO build: returns the
    /// live instance's Base64 state when the Secondary is loaded, empty otherwise. Wired by the
    /// runtime coordinator; optional (persisted blob survives when unset or empty).
    void setSecondaryLiveStateProvider(std::function<juce::String()> provider) noexcept
    {
        secondaryLiveStateProvider_ = std::move(provider);
    }

    /// [Message thread] Primary identity for UI display when the plugin is NOT loaded (the
    /// persisted descriptor name; falls back to the instrument kind). Callers prefer the live
    /// host name when the Primary is loaded.
    [[nodiscard]] juce::String getPrimaryIdentityNameForUi() const noexcept
    {
        if (pendingGenericVst3DescriptorValid_ && pendingGenericVst3Descriptor_.name.isNotEmpty())
        {
            return pendingGenericVst3Descriptor_.name;
        }
        return experimentalInstrumentKind_;
    }

    /// [Message thread] P1H Save As rehoming: last known ABSOLUTE file of the referenced
    /// generation asset (invalid File when unknown or silent generation). Runtime-only hint —
    /// never persisted; captured where the project folder is authoritatively known (project
    /// load, autosave recovery, publication) so a later Save As can copy the asset even after
    /// the session's save path was cleared (autosave recovery clears it).
    [[nodiscard]] const juce::File& getProxyAssetSourceHint() const noexcept
    {
        return proxyAssetSourceHint_;
    }
    void setProxyAssetSourceHint(const juce::File& sourceFile) noexcept
    {
        proxyAssetSourceHint_ = sourceFile;
    }

    /// [Message thread] P1F publication: replace the in-memory proxy metadata after a SUCCESSFUL
    /// atomic publication (§16.3 step 7). Cache metadata only: creates NO musical undo entry,
    /// rewrites NO musical track state, and does not itself trigger/wait for a project save —
    /// the next normal save simply persists it (the save DTO already reads these fields).
    void setProxyMetadataFromPublication(const ProjectFileProxyMetadataV20& metadata) noexcept
    {
        proxyMetadata_ = metadata;
        hasProxyMetadata_ = true;
        proxyPublishedThisSession_ = true;
    }

    /// True when `setProxyMetadataFromPublication` ran in THIS app session. P1G §12.3 pairing:
    /// an in-session publication rendered from the live in-memory state, so the state component
    /// pairs directly without the persisted save-pairing stamp.
    [[nodiscard]] bool wasProxyPublishedThisSession() const noexcept
    {
        return proxyPublishedThisSession_;
    }

    /// [Message thread] P1 acceptance correction: the published proxy metadata for the
    /// METADATA-ONLY checkpoint. Deliberately DISTINCT from ordinary-Save stamping: a normal
    /// user Save stamps `primaryStateRevisionAtSave` with the live semantic revision because
    /// that same Save captures the plugin-state blob the stamp pairs with. The checkpoint
    /// saves NO blob, so this accessor never reads the checkpoint-time live revision (a
    /// notification-volatile Primary may have bumped it since the last Save, which would
    /// forge or destroy the §12.3 pairing evidence).
    ///
    /// `outSavedStatePairingProven` is the FIRST-GENERATION proof (steering §12.3/§18.4): true
    /// only when this controller's runtime record of the revision belonging to the Primary
    /// blob in the last successfully saved/loaded main project file EQUALS the publication's
    /// `primaryStateRevisionAtPublish`. The record is promoted only after a successful full
    /// Save (from the exact value captured together with the blob), initialized after a
    /// successful load-time state restore, never replaced by later live bumps, and invalidated
    /// on failed Save. Because the semantic revision is monotonic per session, a stale record
    /// can never equal a later publication revision — the equality itself is the proof. When
    /// proven, `out.primaryStateRevisionAtSave` is stamped equal to
    /// `primaryStateRevisionAtPublish` so a first-ever proxy (no prior proxy block in the
    /// saved file) checkpoints without a second user Save. When not proven, the checkpoint
    /// transaction falls back to preserving the stamp already recorded in the saved file, or
    /// refuses. False when no proxy is published.
    [[nodiscard]] bool getProxyMetadataForCheckpoint(ProjectFileProxyMetadataV20& out,
                                                     bool& outSavedStatePairingProven) const;

    /// [Message thread] Called by ProjectIoCoordinator immediately after a SUCCESSFUL full
    /// user Save (never autosave: the autosave file is not the main `.dalproj`, so its blob
    /// must never become checkpoint pairing evidence). Promotes the candidate revision that
    /// `buildExperimentalInstrumentProjectBlock` recorded together with the state blob it
    /// captured into that save. No-op when the save captured no live blob (the on-disk blob —
    /// and any existing association — round-tripped unchanged).
    void noteMainProjectSavePersisted() noexcept
    {
        savedPrimaryBlob_.noteMainProjectSavePersisted();
    }

    /// [Message thread] Failed full Save or project replacement: drop both the record and any
    /// pending candidate. Checkpoints then refuse until the next successful Save re-proves pairing.
    void invalidateSavedPrimaryBlobAssociation() noexcept
    {
        savedPrimaryBlob_.invalidate();
    }

    /// [Message thread] Piano roll / pattern edits: republish audio snapshot (note grid + gate).
    void notifyClipPatternMutated(InstrumentMidiClipId clipId) noexcept;

    /// BPM / timeline note timing changed (ticks→samples); does **not** rewrite `lengthSamples` from grid.
    void notifyClipExperimentalMusicalTimingChanged() noexcept;

    /// Clips always play at the project tempo: overwrite every clip's `pattern.bpm` with the session's
    /// project BPM and republish timing when anything changed. Message thread only; no-op without a session.
    void alignClipTemposToProjectTempo() noexcept;

    /// Arrangement import: append one timeline-MIDI clip anchored at `startSamples`. Message thread only.
    /// The clip adopts the **project tempo** (file tempo events are ignored; note ticks preserve bar/beat
    /// positions). Returns **0** when no instrument shell is active (`!trackActive_`).
    [[nodiscard]] InstrumentMidiClipId appendImportedTimelineMidiClipAtSamples(
        std::vector<TimelineMidiNote> timelineNotes,
        std::int64_t startSamples,
        juce::String suggestedName);

    /// Arrangement double-click on empty lane space: append an empty timeline-mode clip (no notes yet)
    /// anchored at `startSamples`, defaulting to two project-tempo bars. Message thread only.
    /// Returns **0** when no instrument shell is active (`!trackActive_`).
    [[nodiscard]] InstrumentMidiClipId createEmptyTimelineMidiClipAtSamples(std::int64_t startSamples);

    /// Live MIDI recording: append one finished take as a clip whose window is exactly the take
    /// (`startSamples`, `lengthSamples`; anchor = start). `pattern` arrives in the project tempo
    /// and PPQ with notes / CC / pitch bend already in clip ticks; it is normalized here (CC and
    /// pitch-bend duplicate identities resolved, nothing interpolated). Message thread only;
    /// returns **0** when no shell is active. Callers wrap this in the recording undo step.
    [[nodiscard]] InstrumentMidiClipId appendRecordedTimelineMidiClip(ExperimentalMidiPattern pattern,
                                                                     std::int64_t startSamples,
                                                                     std::int64_t lengthSamples,
                                                                     juce::String name);

    /// Arrangement move: shift all currently selected MIDI clips by `deltaSamples`. Clamps as a group so no
    /// clip starts before sample 0. Returns false if nothing changed.
    [[nodiscard]] bool moveSelectedInstrumentMidiClipsByDeltaSamples(std::int64_t deltaSamples) noexcept;

    /// Group move: shift these clips by `deltaSamples` with no clamp. Returns false without
    /// mutating when any id is missing or any start would become negative. `deltaSamples == 0`
    /// is success and publishes nothing.
    [[nodiscard]] bool shiftInstrumentMidiClipsByDelta(const std::vector<InstrumentMidiClipId>& ids,
                                                       std::int64_t deltaSamples) noexcept;

    /// Arrangement delete: remove clips by id on this lane. Prunes selection and republishes render snapshot.
    /// Returns false when nothing was removed.
    [[nodiscard]] bool removeInstrumentMidiClipsByIds(const std::vector<InstrumentMidiClipId>& ids) noexcept;

    /// Arrangement paste: append copies of `snapshotsInOrder` with new ids and supplied timeline positions.
    /// `startAndAnchorsInOrder[i]` is `(startSamples, timelineAnchorSamples)` aligned with `snapshotsInOrder`.
    /// Returns new ids in the same order (empty on failure / inactive track / size mismatch).
    [[nodiscard]] std::vector<InstrumentMidiClipId> appendDeepCopiedInstrumentMidiClips(
        const std::vector<InstrumentMidiClip>& snapshotsInOrder,
        const std::vector<std::pair<std::int64_t, std::int64_t>>& startAndAnchorsInOrder) noexcept;

    /// Replace multi-selection in traversal order; active clip is the last element (keyboard/editor focus).
    void replaceInstrumentMidiClipSelectionOrdered(std::vector<InstrumentMidiClipId> orderedIds) noexcept;

    /// Merge events: remove every clip in `ids` and insert `merged` (given a new id) at
    /// `insertIndexAfterRemoval` in the remaining stack (clamped), so its layer relative to the
    /// other clips is chosen by the caller. The merged clip becomes the only selected clip.
    /// Returns the new id, or 0 without mutating when the track is inactive or any id is missing.
    [[nodiscard]] InstrumentMidiClipId replaceInstrumentMidiClipsWithMergedClip(
        const std::vector<InstrumentMidiClipId>& ids,
        InstrumentMidiClip merged,
        std::size_t insertIndexAfterRemoval) noexcept;

    /// [Message thread, pure] The render bake of one clip stack (bottom → top; null and
    /// non-positive-length clips are skipped): layering, note segments, CC / pitch-bend streams
    /// with chase and sustain release. Fills `notes`, `clips`, `ccStreams` and
    /// `pitchBendStreams` of `outSnap`. `publishRenderSnapshot` uses exactly this, so Merge events
    /// can compare the bake of a candidate stack with the live one.
    static void bakeLayeredClipEvents(const std::vector<const InstrumentMidiClip*>& clipsBottomToTop,
                                      double sampleRate,
                                      int forcedMidiChannel,
                                      InstrumentTrackRenderSnapshot& outSnap);

    /// Timeline-authoritative clips only (`timelineNotes` non-empty): set visible arrangement bounds without
    /// moving `timelineAnchorSamples`. Supports inward trim (hide notes) and outward trim (empty regions
    /// before the anchor or after the natural pattern end). Note timing stays fixed in session samples.
    /// Returns false when unchanged or clip not eligible.
    [[nodiscard]] bool applyInstrumentMidiClipVisibleTrim(InstrumentMidiClipId id,
                                                           std::int64_t newVisibleStartSamples,
                                                           std::int64_t newVisibleLengthSamples) noexcept;

    /// Split one timeline clip at `splitSamples`, which must lie strictly inside the visible window.
    /// The left clip keeps its id, start and `timelineAnchorSamples`; the right clip is new, with the
    /// same anchor and a window that begins at the split. The content is divided, not copied, so
    /// extending either half later reveals an empty region. A note belongs to the half its note-on
    /// lies in; a note that crosses the split stays on the left and ends at the split. CC and pitch
    /// bend are divided too, each stream keeping one neighbour across the split unless a point sits
    /// exactly on it. Playback is unchanged. Same controller, so the track's instrument and MIDI
    /// channel are untouched.
    [[nodiscard]] bool splitInstrumentMidiClip(InstrumentMidiClipId id, std::int64_t splitSamples) noexcept;

    /// Insert silence (`domain/InsertSilence.h`): every clip of this source is mapped through the
    /// plan in one pass, layer order kept, one render publish. A clip whose window ends at or
    /// before P is untouched. One that starts at or after P moves by L (window, anchor and the
    /// editor viewport; ticks are relative to the anchor, so nothing moves twice). One whose window
    /// crosses P is split there, unlike the scissors' right half the new right clip moves by L:
    ///  * the left clip keeps its id, anchor and every note whose note-on lies before P; a note
    ///    running across P ends at P (the scissors' rounding);
    ///  * the right clip (new id, placed directly above the left one in the stack, unselected)
    ///    keeps the notes from P on, and a note that was sounding across P resumes as a NEW note at
    ///    P + L with the remaining length, same pitch, velocity, off-velocity and channel;
    ///  * CC and pitch bend are divided like the scissors (one neighbour across the cut), so the
    ///    right clip restates the controller values at its start; the bake's pedal-up at a clip's
    ///    own end releases a sustain still held at P, and nothing is created inside [P, P + L).
    /// Notes outside a clip's window stay outside it. Returns false (nothing changed) when this
    /// source is not active or a position would pass `insert_silence::kMaxTimelineSample`.
    [[nodiscard]] bool applyInsertSilence(const insert_silence::Plan& plan) noexcept;
    /// Latest window end of any clip (0 when none), for validating an insertion before it starts.
    [[nodiscard]] std::int64_t latestClipEndSamples() const noexcept;

    /// Effective delta after clamping the current selection so every clip stays at or past sample 0.
    [[nodiscard]] std::int64_t clampInstrumentMidiClipMoveDeltaForCurrentSelection(
        std::int64_t deltaSamples) const noexcept;

    /// Set the user-facing clip name (trimmed). Returns false when unknown id, empty after trim,
    /// or unchanged. Display/persistence metadata only — playback and note data untouched.
    [[nodiscard]] bool renameInstrumentMidiClip(InstrumentMidiClipId id, juce::String newName) noexcept;

    [[nodiscard]] std::shared_ptr<const InstrumentTrackRenderSnapshot> loadRenderSnapshotForAudioThread() const noexcept
    {
        return std::atomic_load_explicit(&renderSnapshot_, std::memory_order_acquire);
    }

    /// [Audio thread] Sample-accurate Groove Agent MIDI for one render segment (half-open times).
    /// When `outMidiEventsEmitted` is non-null, increments once per successful `audioThread_addMidiEventForCurrentBlock`.
    /// `soloSuppressNewEvents` (derived per block from `SoloMuteView`): pending note-offs are
    /// still delivered/flushed first — a suppression TRANSITION is treated as a discontinuity so
    /// sounding notes are released immediately — then CC/pitch-bend/note scheduling is skipped,
    /// exactly like the recording suppression gate. Never a global All Notes Off: other sources
    /// sustaining notes in the same destination host are untouched.
    /// `soloForceAudibleOverridesMute` (also per block from `SoloMuteView`): gate on
    /// `playbackEnabledIgnoringMute` instead of `playbackEnabled` — an explicitly soloed but
    /// base-muted lane delivers its events; transitions are discontinuities like the suppress gate.
    void audioThread_scheduleTransportMidiForSegment(ExperimentalInstrumentHost& host,
                                                     std::int64_t timelineSegStart,
                                                     int segNumSamples,
                                                     int bufferOffsetInDevice,
                                                     bool forceDiscontinuity,
                                                     int deviceBlockNumSamples,
                                                     int* outMidiEventsEmitted = nullptr,
                                                     bool soloSuppressNewEvents = false,
                                                     bool soloForceAudibleOverridesMute = false) noexcept;

    /// [Audio thread] Stop/flush: this controller's pending note-offs, then CC64=0 on channels
    /// where it last sent the pedal down. No All Notes Off and no All Sound Off — a live note
    /// on the same instrument stays. CC64 is channel-wide, so that pedal-up also lifts sustain
    /// from a live note that was already released and held only by the pedal.
    void audioThread_flushTransportMidi(ExperimentalInstrumentHost& host,
                                        int offsetInDevice,
                                        int deviceBlockNumSamples) noexcept;

    /// [Audio thread] Source-specific cleanup for `TrackKind::Midi` reroute/disconnect: emits only
    /// **this source's** pending note-offs into `host` — deliberately **no** `allNotesOff`, because
    /// the destination may be sustaining notes from its own clips or other MIDI sources.
    void audioThread_flushPendingTransportOffsInto(ExperimentalInstrumentHost& host,
                                                   int offsetInDevice,
                                                   int deviceBlockNumSamples) noexcept;

    // --- [Audio thread] MIDI-track routing state (Phase B) -------------------
    // A `TrackKind::Midi` source schedules into whichever destination host the engine resolves per
    // block. The engine records the destination it last delivered to, so that on reroute it can
    // flush this source's pending note-offs into the **old** destination (releasing only this
    // source's sounding notes) before scheduling into the new one. Instrument lanes never use this.
    [[nodiscard]] TrackId audioThread_getLastRoutedDestTrackId() const noexcept
    {
        return rtLastRoutedDestTrackId_;
    }
    void audioThread_setLastRoutedDestTrackId(const TrackId destTrackId) noexcept
    {
        rtLastRoutedDestTrackId_ = destTrackId;
    }
    /// [Audio thread] Drop pending note-offs without emitting them (old destination no longer
    /// exists — its plugin teardown already silenced everything it was playing).
    void audioThread_dropPendingTransportOffs() noexcept
    {
        rtPendingOffCount_ = 0;
        rtLastSegEndTimeline_ = -1;
        rtTransportSustainMask_ = 0;
    }

private:
    void pruneInstrumentMidiClipSelectionToExistingClips() noexcept;
    /// Committed-move layer rule (see the header comment): moved clips free of overlap go on top.
    void promoteMovedClipsFreeOfOverlapToTop(const std::vector<InstrumentMidiClipId>& movedIds) noexcept;

    [[nodiscard]] bool computeInstrumentLoadedFromHost() const noexcept;

    /// Null on plugin-less MIDI content controllers; see the constructor doc.
    ExperimentalInstrumentHost* host_ = nullptr;
    Session* session_ = nullptr;
    TrackId experimentalDomainTrackId_ = kInvalidTrackId;
    bool trackActive_ = false;
    bool instrumentLoaded_ = false;
    InstrumentMidiClipId nextClipId_ = 1;
    /// UI-only multi-selection; active clip is `back()`. Not serialized or part of musical undo snapshots.
    std::vector<InstrumentMidiClipId> selectedClipIds_;
    std::vector<std::unique_ptr<InstrumentMidiClip>> clips_;
    bool powerOn_ = true;
    bool muted_ = false;
    bool isActive_ = false;

    juce::String requiredKitName_;
    juce::String pendingPluginStateBase64_;
    bool pendingPluginWasLoadedOnSave_ = false;
    /// Plug-in fields kept while the Primary is unloaded (track Off); see
    /// `captureRetainedPrimaryRowForUnload`.
    std::optional<ProjectFileExperimentalInstrumentTrackV1> retainedPrimaryRow_;
    /// Set only inside `reloadPrimaryFromRetainedRow`: the autoload runs although the row is Off.
    bool loadWhileOff_ = false;
    /// The autoload paths call this first: on an Off row it moves the pending plug-in fields into
    /// the retained row and returns true (nothing is instantiated).
    bool deferPendingAutoloadWhileOff();
    bool pendingProjectGrooveAutoload_ = false;
    bool pendingProjectHalionSonicAutoload_ = false;
    bool pendingProjectGenericVst3Autoload_ = false;
    bool pendingGenericVst3DescriptorValid_ = false;
    ProjectFileGenericVst3DescriptorV1 pendingGenericVst3Descriptor_;
    juce::String pendingAdvisoryPluginBundlePath_;
    juce::String pendingInstrumentKind_;
    /// Persisted/display DTO kind for this lane (`GrooveAgentSE` / `HALionSonic`). Not consulted on audio thread.
    juce::String experimentalInstrumentKind_;

    // --- v20 proxy/identity persistence round-trip (P1B; steering §12.2) -------------------------
    /// `PluginDescription::version` as loaded from the project (F1v). Save prefers the live loaded
    /// plugin's fresh version and falls back to this when no plugin is loaded, so the persisted
    /// version survives save-without-plugin round-trips. Empty = unknown.
    juce::String persistedPluginVersion_;
    /// Retained Primary identity/state as loaded from the project (missing-Primary round-trip,
    /// steering §12): the save DTO builder falls back to these when the Primary is NOT loaded at
    /// save time, so a machine without the plugin can edit and Save/Save As without replacing the
    /// saved descriptor, bundle path or last successfully saved state blob with empty runtime
    /// values. `mutable` for the same reason as `savedPrimaryBlob_`: the const save DTO builder
    /// refreshes them from the live plugin at capture time, so they always hold the last
    /// known-good Primary data. Cleared on project replacement; never populated from Secondary.
    mutable bool persistedGenericVst3DescriptorValid_ = false;
    mutable ProjectFileGenericVst3DescriptorV1 persistedGenericVst3Descriptor_;
    mutable juce::String persistedPrimaryBundlePath_;
    mutable juce::String persistedPrimaryStateBase64_;
    /// Published Primary proxy metadata (absent ⇒ no proxy). Opaque round-trip in P1B — no render
    /// engine consumes it yet; P1F publication will own updates.
    bool hasProxyMetadata_ = false;
    ProjectFileProxyMetadataV20 proxyMetadata_;
    bool proxyPublishedThisSession_ = false;
    /// P1 first-generation pairing record (steering §12.3/§18.4). See
    /// `proxy_checkpoint::SavedPrimaryBlobRevisionRecord`. `mutable` because the const save
    /// DTO builder records the capture-time candidate; only `noteMainProjectSavePersisted`
    /// promotes it after a confirmed full user Save. Live semantic-revision bumps never
    /// write this record.
    mutable proxy_checkpoint::SavedPrimaryBlobRevisionRecord savedPrimaryBlob_;
    /// Per-destination update mode (steering §18.1): "auto" | "onSave" | "manual" | "off".
    juce::String proxyUpdateMode_ { "manual" };
    juce::File proxyAssetSourceHint_; ///< P1H Save As rehoming (runtime-only, see accessor)
    /// v21 Secondary instrument configuration (P2; steering §17, PID-009). Fully independent of
    /// the Primary fields above and never a proxy-fingerprint input. The state blob is `mutable`
    /// for the same reason as `savedPrimaryBlob_`: the const save DTO builder refreshes it from
    /// the live Secondary instance (via `secondaryLiveStateProvider_`) at capture time.
    bool hasSecondary_ = false;
    ProjectFileGenericVst3DescriptorV1 secondaryDescriptor_;
    juce::String secondaryPluginBundlePath_;
    mutable juce::String secondaryPluginStateBase64_;
    int secondaryForcedMidiChannel_ = 0;
    std::function<juce::String()> secondaryLiveStateProvider_;

    double timelineSampleRate_ = 48000.0;

    /// Per MIDI note (0–127): optional manual label and optional autoPlugin label (both may exist; manual wins in UI).
    /// Distinct keys are erased when both strings are empty. Not part of musical undo snapshots.
    struct DrumLabelLayers
    {
        juce::String manual;
        juce::String autoPlugin;
    };

    std::map<int, DrumLabelLayers> drumLabels_;

    /// Rate limit for `requestPluginDrumNameProbeIfUnlabeled` (millisecond counter of the last request).
    std::uint32_t lastDrumNameProbeRequestMs_ = 0;

    void pruneDrumLabelLayersIfUnused(int midiNote) noexcept;

    std::atomic<std::shared_ptr<const InstrumentTrackRenderSnapshot>> renderSnapshot_;
    std::uint32_t nextSnapshotRevision_ = 1;
    /// [Message thread] Dedup fingerprint for instrument-render snapshots; **`appendExperimentalPlaybackRoutingLogLine`
    /// runs only when** `MINIDAW_DIAG_PLAYBACK_ROUTING` is non-zero (default **`0`** — `DiagnosticBuildFlags.h`).
    /// When disabled, fingerprints still advance but nothing is written to `experimental-playback-routing.log`.
    juce::String lastExperimentalPlaybackRoutingRenderFingerprint_;

    void publishRenderSnapshot();
    /// Second half of `publishRenderSnapshot`: diagnostics fingerprint + the atomic publish.
    void publishBakedRenderSnapshot(std::shared_ptr<InstrumentTrackRenderSnapshot> snap);
    void clearExperimentalInstrumentStateForProjectLoad();

    // --- Audio thread only (I3e transport MIDI; `audioThread_*` entry points) ---
    struct PendingTransportNoteOff
    {
        std::int64_t dueAbsSample = 0;
        int midiNote = 0;
        int midiChannel = 1;
        /// Release velocity from the originating note (carried so a note-off deferred across block
        /// boundaries still sends the note's own value).
        int offVelocity = 64;
    };

    static constexpr int kMaxPendingTransportOffs = 256;
    std::array<PendingTransportNoteOff, kMaxPendingTransportOffs> rtPendingOffs_{};
    int rtPendingOffCount_ = 0;
    std::int64_t rtLastSegEndTimeline_ = -1;
    std::uint32_t rtLastSnapshotRevision_ = 0;

    /// [Audio thread] Last CC value delivered per snapshot `ccStreams` slot (−1 = nothing sent
    /// yet → the next discontinuity chases). Indexed parallel to the snapshot's stream list and
    /// invalidated on every snapshot revision bump. Fixed size: streams beyond the cap simply
    /// lose the resend-suppression (still correct, just less deduplication).
    static constexpr int kMaxRtCcStreams = 64;
    std::array<int, (size_t)kMaxRtCcStreams> rtCcLastSentValue_{};
    /// Bit (channel − 1) where this controller last delivered CC64 above 0. Cleared when it
    /// sends the pedal up, or when the destination is gone and nothing can be delivered.
    std::uint16_t rtTransportSustainMask_ = 0;
    /// [Audio thread] CC64=0 for every channel in `rtTransportSustainMask_`, then clear it.
    void audioThread_releaseTransportOwnedSustain(ExperimentalInstrumentHost& host,
                                                  int offsetInDevice) noexcept;
    /// Chases every stream at `timelineSegStart` and emits due in-segment CC events, keeping
    /// per-stream dedup state. Runs before note-ons so a CC at a note's start precedes its
    /// Note On in the block buffer (insertion order is preserved at equal offsets).
    void audioThread_scheduleCcForSegment(ExperimentalInstrumentHost& host,
                                          const InstrumentTrackRenderSnapshot& snap,
                                          std::int64_t timelineSegStart,
                                          std::int64_t segEnd,
                                          bool discontinuity,
                                          int bufferOffsetInDevice,
                                          int deviceBlockNumSamples,
                                          int* outMidiEventsEmitted) noexcept;
    /// Pitch-bend delivery memory per effective channel slot (parallel to
    /// `InstrumentTrackRenderSnapshot::pitchBendStreams`, at most 16); -1 = nothing delivered yet.
    /// Reset together with `rtCcLastSentValue_` on every discontinuity that forgets CC memory.
    static constexpr int kMaxRtPitchBendStreams = 16;
    std::array<int, (size_t)kMaxRtPitchBendStreams> rtPitchBendLastSentValue_{};
    /// Same contract as `audioThread_scheduleCcForSegment` for the pitch-bend streams (runs right
    /// after CC, before note-ons).
    void audioThread_schedulePitchBendForSegment(ExperimentalInstrumentHost& host,
                                                 const InstrumentTrackRenderSnapshot& snap,
                                                 std::int64_t timelineSegStart,
                                                 std::int64_t segEnd,
                                                 bool discontinuity,
                                                 int bufferOffsetInDevice,
                                                 int deviceBlockNumSamples,
                                                 int* outMidiEventsEmitted) noexcept;
    /// [Audio thread] Destination the engine last delivered this Midi source's events to.
    TrackId rtLastRoutedDestTrackId_ = kInvalidTrackId;

    /// P2: one-shot transport chase request (see `noteTransportHostSwappedForChase`). Set on the
    /// message thread when the track's transport host was swapped (Primary/proxy <-> Secondary);
    /// consumed by the next `audioThread_scheduleTransportMidiForSegment` as a discontinuity so
    /// the newly active host receives the chased CC state instead of stale delivery memory.
    std::atomic<bool> rtForceTransportChaseOnce_{ false };

    /// Live-MIDI take on this source row (see `setTransportClipsSuppressedForRecording`).
    std::atomic<bool> rtSuppressTransportClipsForRecording_{ false };

    /// [Audio thread only] Last `soloSuppressNewEvents` seen by the transport scheduler: a
    /// transition in either direction is treated as a segment discontinuity (pending note-offs
    /// flushed immediately, CC memory re-chased on resume) so toggling Solo during playback never
    /// leaves hanging notes and never requires a global All Notes Off.
    bool rtLastSoloSuppressNewEvents_ = false;
    /// [Audio thread only] Last `soloForceAudibleOverridesMute` seen — same transition rule.
    bool rtLastSoloForceAudible_ = false;

public:
    /// [Message thread] The playback registry swapped this track's transport host (steering §17
    /// Secondary activation/deactivation). The next scheduled transport segment re-chases CC
    /// state and flushes pending note-off memory into the newly active host.
    void noteTransportHostSwappedForChase() noexcept
    {
        rtForceTransportChaseOnce_.store(true, std::memory_order_release);
    }
};

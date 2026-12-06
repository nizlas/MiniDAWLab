#pragma once

#include <JuceHeader.h>

#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "domain/Track.h"
#include "instruments/InstrumentTrackController.h"
#include "io/ProjectFile.h"

#include "ui/experimental/ExperimentalMidiEditorWindow.h"

class Transport;
class Session;
class RecorderService;
class ExperimentalInstrumentHost;
class TimelineViewportModel;

using InstrumentMusicalUndoSnapshot = ProjectFileExperimentalInstrumentTrackV1;

/// Owns MIDI editor clip binding, external transport shortcuts, undo UI hooks, and device timeline sample-rate sync for instrument clips.
/// `midiEditorWindow` remains allocated on `TransportControlsContent`; presenter holds it by reference.
class MidiEditorPresenter final
{
public:
    struct Callbacks
    {
        std::function<InstrumentTrackController*(TrackId)> getInstrumentControllerForTrack;
        std::function<ExperimentalInstrumentHost*(TrackId)> getInstrumentHostForTrack;

        std::function<void(const juce::String&, std::function<bool()>)> executeUndoableInstrumentEdit;

        std::function<void()> invokeUndo;
        std::function<void()> invokeRedo;
        std::function<void()> invokePlayPauseToggle;
        std::function<void()> invokeStopOrSeek;
        std::function<void()> invokeRecordToggle;
        std::function<void()> invokeJumpToLeftLocator;

        std::function<bool()> isCountInActive;
        std::function<bool()> isUiInputBlockedByRecording;

        std::function<void()> repaintInstrumentTrackRows;
        std::function<void()> refreshInstrumentUi;

        /// Same as legacy `TransportControlsContent::syncInstrumentClipTimelineFromDevice` (staging + all keyed controllers receive device sample-rate).
        std::function<void(double sampleRate)> applyInstrumentClipTimelineSampleRate;

        /// After MIDI editor changes shared `Session` arrangement snap resolution: refresh main toolbar combo (no extra snap math).
        std::function<void()> syncArrangementSnapToolbarFromSession;

        /// Ctrl+S from the MIDI editor: same save flow as File -> Save Project (`ProjectIoCoordinator`).
        std::function<void()> invokeSaveProject;
    };

    MidiEditorPresenter(Transport& transport,
                        Session& session,
                        juce::AudioDeviceManager& deviceManager,
                        RecorderService& recorder,
                        TimelineViewportModel& timelineViewport,
                        std::unique_ptr<ExperimentalMidiEditorWindow>& midiEditorWindow,
                        Callbacks callbacks);

    void openMidiEditorForInstrumentClip(TrackId timelineInstrumentTrackId,
                                         InstrumentMidiClipId clipId);
    /// Opens every listed MIDI event in the one editor. `activeClip` is the initial active member
    /// when it is in the list. Audio events are not passed in. Does not merge the events.
    void openMidiEditorForInstrumentClips(
        TrackId activeTrack,
        InstrumentMidiClipId activeClip,
        const std::vector<std::pair<TrackId, InstrumentMidiClipId>>& members);
    void detachToScratchAfterMissingInstrumentClip(const juce::String& reasonForUser);
    void rebindAfterInstrumentMusicalUndo();

    /// [Message thread] Called synchronously after any instrument clip edit that can remove or move
    /// clips (cross-track move, delete, paste). If the editor's bound clip no longer exists on its
    /// opened track, its raw `boundTimelineClip_`/pattern pointers dangle, so the editor is detached
    /// to scratch here — before the controller's async change message can re-enter and dereference
    /// the freed clip (the "crash when moving the copied event" use-after-free). A no-op when no
    /// editor is open or the bound clip is still present, so ordinary note edits are unaffected.
    void detachOpenEditorIfBoundClipMissing() noexcept;
    void refreshInstrumentUiIfOpen();
    void syncInstrumentClipTimelineFromDevice();

    /// When `Session` timeline ruler format (BBT / seconds) changes; updates MIDI editor toolbar if open.
    void syncTimelineRulerFormatUiIfEditorOpen();

    /// Main-window snap changed or project loaded; refresh MIDI editor snap toggle + resolution if open.
    void refreshArrangementSnapMirrorFromSession() noexcept;

    /// After seeking from shortcuts that already moved the session playhead (`invokeJumpToLeftLocatorFromWindowShortcut`).
    void notifyMidiEditorExternalTransportSeekIfOpen(std::int64_t targetSample) noexcept;

    [[nodiscard]] std::optional<TrackId> openedTrackId() const noexcept;

    [[nodiscard]] ExperimentalMidiEditorWindow* midiEditorWindow() const noexcept;

    void snapshotOpenClipViewportFromRollIfOpen() noexcept;
    void resetWindowAndBooking() noexcept;

    /// Project load: remember (or clear) saved MIDI editor window bounds and internal view state
    /// for this project. Never opens the editor here (see `tryRestoreMidiEditorWorkspaceAfterProjectLoad`).
    void setMidiEditorWindowBoundsFromLoadedProject(const ProjectFileV1& projectFile) noexcept;

    /// Project save: live window bounds if the editor window exists (even hidden), else the last
    /// remembered bounds (from load or a previously open editor). nullopt = omit from project file.
    [[nodiscard]] std::optional<ProjectFileMainWindowBoundsV1>
    getMidiEditorWindowBoundsForProjectSave() noexcept;

    /// Project save (Conny 1B): open state + bound track/clip + internal view. Only returned while
    /// the editor window is actually visible; a closed editor omits the workspace (no auto-reopen).
    [[nodiscard]] std::optional<ProjectFileMidiEditorWorkspaceV1>
    getMidiEditorWorkspaceForProjectSave() noexcept;

    /// After a completed project load: reopen the MIDI editor when the project saved it as open.
    /// Missing track/clip is skipped safely with a project-load diagnostic line. Never opens plugin
    /// editor windows.
    void tryRestoreMidiEditorWorkspaceAfterProjectLoad(const ProjectFileV1& projectFile) noexcept;

    /// Window placement group switch (not a project load). `bounds` (when given) replaces the
    /// remembered bounds and is applied, fitted to the screens, to an existing window. `workspace`
    /// (when given) says whether the editor is shown and on which event, by stable track / clip ids:
    /// open on the same event = bounds only (no re-creation, the edit state is kept); open on
    /// another valid event = reopen there; a missing track / event is skipped (logged, editor left
    /// as it is); closed = hide the editor like its close button. Never marks the project dirty.
    void applyWindowPlacementGroup(const ProjectFileMainWindowBoundsV1* bounds,
                                   const ProjectFileMidiEditorWorkspaceV1* workspace) noexcept;

    /// Merge events replaced `oldIds` on `trackId` with `newId` (called inside the undo step, right
    /// after the replacement). When the open editor shows one of the old events it re-binds to the
    /// merged event at once (the old clip objects are gone). The replacement is remembered so undo
    /// re-binds to the original events and redo to the merged one again (`rebindAfterInstrumentMusicalUndo`).
    /// An editor that showed none of them is left as it is.
    void noteMidiClipsReplaced(TrackId trackId, const std::vector<InstrumentMidiClipId>& oldIds, InstrumentMidiClipId newId);

    // --- Keep on top ----------------------------------------------------------------------------
    /// The editor's Keep on top state for this project / placement group. Remembered here, not in
    /// the window, so it survives closing the editor, switching events, re-binding after undo / redo
    /// and re-creating the window; applied to the window whenever one exists. Never opens, shows or
    /// focuses the editor. Window order only (`ExperimentalMidiEditorWindow::setKeepOnTop`).
    [[nodiscard]] bool keepOnTop() const noexcept { return keepOnTop_; }
    void setKeepOnTop(bool on) noexcept;
    /// The window the editor is kept in front of (DAL's main window).
    void setKeepOnTopOwnerProvider(std::function<juce::Component*()> provider);

    /// When deleting an instrument lane / track that had the MIDI editor targeted at it.
    void resetWindowAndBookingIfOpenOnTrack(TrackId tid) noexcept;

private:
    [[nodiscard]] ExperimentalMidiTransportCommands makeMidiEditorTransportCommands();
    void wireMidiEditorForOpenClip(TrackId timelineInstrumentTrackId, InstrumentMidiClip* clip);

    Transport& transport_;
    Session& session_;
    juce::AudioDeviceManager& deviceManager_;
    TimelineViewportModel& timelineViewport_;
    std::unique_ptr<ExperimentalMidiEditorWindow>& midiEditorWindow_;
    Callbacks callbacks_;
    struct OpenCohortMember
    {
        TrackId trackId = kInvalidTrackId;
        InstrumentMidiClipId clipId = 0;
        int trackOrder = 0;
        std::int64_t startSamples = 0;
    };
    std::vector<OpenCohortMember> openCohort_;
    ExperimentalInstrumentHost* windowHost_ = nullptr;
    /// While a track delete is tearing down this host, audition lookup must not hand it out.
    ExperimentalInstrumentHost* suppressAuditionHost_ = nullptr;
    void publishOpenCohortToWindow(ExperimentalInstrumentHost* suppressHost);
    /// Drops members whose clip is gone. If the active member is gone, picks another. Detaches
    /// when none remain. Returns false when the editor was detached.
    bool reconcileOpenCohort(const juce::String& detachReasonIfEmpty);
    [[nodiscard]] ExperimentalInstrumentHost* auditionHostForTrack(TrackId trackId) const;

    std::optional<TrackId> midiEditorOpenedForInstrumentTrackId_;
    /// Last known MIDI editor window bounds for the current project (loaded or user-moved).
    std::optional<ProjectFileMainWindowBoundsV1> midiEditorWindowBoundsMemo_;
    /// Last known internal view state (vertical pitch scroll, velocity lane, rows mode) and the
    /// track it belongs to. Track-specific fields are only re-applied when reopening the same track.
    MidiEditorWorkspaceUiState midiEditorUiStateMemo_;
    std::optional<TrackId> midiEditorUiStateMemoTrackId_;
    bool keepOnTop_ = false;
    /// Merge replacements seen while an editor showed the replaced events (bounded, newest last).
    struct ClipReplacement
    {
        TrackId trackId = kInvalidTrackId;
        std::vector<InstrumentMidiClipId> oldIds;
        InstrumentMidiClipId activeOldId = 0;
        InstrumentMidiClipId newId = 0;
    };
    std::vector<ClipReplacement> clipReplacements_;
    /// Undo / redo of a remembered merge: re-bind to the side that exists now. True when re-bound.
    bool rebindAcrossClipReplacement(InstrumentMidiClipId missingBoundId);
    std::function<juce::Component*()> keepOnTopOwnerProvider_;

    void rememberMidiEditorWindowBoundsIfWindowExists() noexcept;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(MidiEditorPresenter)
};

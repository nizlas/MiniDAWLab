#pragma once

#include <JuceHeader.h>

#include <functional>
#include <memory>
#include <optional>
#include <utility>

#include "app/ProjectCloseContract.h"
#include "domain/Track.h"
#include "io/ProjectFile.h"
#include "ui/SnapSettings.h"
#include "util/AsyncLifetimeToken.h"

class Transport;
class Session;
class SessionSnapshot;
class PlaybackEngine;
class PluginInsertHost;
class InstrumentTrackController;
class ExperimentalInstrumentHost;

class ProjectIoCoordinator : private juce::Timer
{
public:
    struct Callbacks
    {
        std::function<InstrumentTrackController*(TrackId)> instrumentCtlByTrackId;
        std::function<void()> snapshotOpenClipViewportFromMidiEditor;

        std::function<void()> clearExperimentalInstrumentRuntimesPreserveBridgeOnly;
        std::function<std::pair<ExperimentalInstrumentHost*, InstrumentTrackController*>(TrackId)> getOrCreateInstrumentRuntimeForTrack;
        /// Phase B: plugin-less controller factory for `TrackKind::Midi` rows ("MidiContent" blocks).
        std::function<InstrumentTrackController*(TrackId)> getOrCreateMidiContentControllerForTrack;
        std::function<void()> syncMidiEditorInstrumentStateFromHost;
        std::function<void()> clearSessionHistory;
        std::function<void()> refreshAllUiAfterLoadedProject;

        std::function<SnapProjectRootFields()> getSnapProjectRootFieldsForSave;
        std::function<void(const SnapProjectRootFields&)> restoreSnapProjectRootFieldsToUi;

        std::function<std::optional<ProjectFileMainWindowBoundsV1>()> getMainWindowBoundsForProjectSave;
        std::function<void(const ProjectFileV1&)> applyMainWindowBoundsFromLoadedProject;
        /// Optional: last known MIDI editor window bounds (live window or memo); nullopt = omit.
        std::function<std::optional<ProjectFileMainWindowBoundsV1>()> getMidiEditorWindowBoundsForProjectSave;
        /// Optional (Conny 1B): open MIDI editor workspace (track/clip/view) for save; nullopt = closed.
        std::function<std::optional<ProjectFileMidiEditorWorkspaceV1>()> getMidiEditorWorkspaceForProjectSave;
        /// Optional (Conny 1B): after load end, reopen the MIDI editor when the project saved it open.
        std::function<void(const ProjectFileV1&)> restoreMidiEditorWorkspaceFromLoadedProject;
        /// Optional: the one mixer window's visibility, bounds and sections. nullopt omits the key.
        std::function<std::optional<ProjectFileMixerWindowV1>()> getMixerWindowForProjectSave;
        /// Optional: after load end, apply that project's mixer mode (or the machine-local fallback).
        std::function<void(const ProjectFileV1&)> restoreMixerWindowFromLoadedProject;
        /// Optional: window placement groups for the writer. `explicitSave` = Save / Save As (the
        /// active group is captured from the displayed windows); false = autosave (stored groups
        /// as they are, nothing captured). nullopt omits the key.
        std::function<std::optional<std::vector<ProjectFileWindowPlacementGroupV1>>(bool explicitSave)>
            getWindowPlacementGroupsForProjectSave;
        /// Optional: at load end, BEFORE the window restores below: take the project's placement
        /// groups (or build group 1 from the legacy window objects), choose the active group from
        /// the machine's preferred number (else the first group) and put that group's placement
        /// into the legacy window fields of `loaded`, which the existing restores then apply.
        std::function<void(ProjectFileV1& loaded)> selectWindowPlacementGroupForLoadedProject;

        /// Optional: transient "Saving project" indicator, invoked right before the project file write.
        std::function<void()> showSavingProjectIndicator;

        // ------------------------------------------------------------------ P1H
        /// Fired right before a loaded project replaces the current one (before instrument
        /// runtimes are cleared): the proxy scheduler obsoletes/cancels old-project jobs and the
        /// update-policy runtime drops its (runtime-only) timers/pending flags.
        std::function<void()> onProjectAboutToBeReplaced;
        /// Fired after a project load completed, with the loaded project's folder. Used to
        /// capture per-destination proxy asset source hints (Save As rehoming) while the asset
        /// location is authoritatively known.
        std::function<void(const juce::File& projectFolder)> onProjectLoaded;
        /// §18.2: fired after every successful EXPLICIT user save (normal and first-time
        /// Save As). Queues proxy work per destination update mode; never waits for rendering.
        /// The autosave path deliberately NEVER fires this (autosave must not trigger renders).
        std::function<void()> onSuccessfulUserSave;
        /// §16.6: fired after a successful FIRST-TIME Save As write, with the new project
        /// folder — copies/validates referenced proxy generation assets into the new layout
        /// (honest nonfatal degradation on failure; the original project is never touched).
        std::function<void(const juce::File& projectFolder)> rehomeProxyAssetsAfterSaveAs;
        /// Optional (staged load): the component the progress window is centred over (main window).
        std::function<juce::Component*()> getProgressWindowAnchor;

        /// Optional (v26): arrangement row heights (preset key + every row's actual px) for save
        /// — explicit saves, Save As and autosave all pass the same snapshot to the writer.
        std::function<std::optional<ProjectFileTrackRowHeightsV1>()> getTrackRowHeightsForProjectSave;
        /// Optional (v26): after load end, apply saved row heights + preset default. Always invoked
        /// (even for pre-v26 files) so an older project resets to its historical Medium look.
        std::function<void(const ProjectFileV1&)> applyTrackRowHeightsFromLoadedProject;

        /// Optional: restore-if-minimized + foreground + keyboard focus on the main window.
        /// Fired once when a user-initiated open finishes (after the progress window is gone and
        /// after mixer / MIDI editor restore). Not used by autosave, playback, or stability loads.
        std::function<void()> activateMainWindowForUserAttention;

        /// [Message thread] Stop transport UI, close the MIDI editor and clear instrument lanes.
        /// Does not unload plugins. Called once at the start of a staged project close.
        std::function<void()> prepareProjectCloseUi;
        /// [Message thread] How many instrument hosts still have a loaded plugin.
        std::function<int()> countLoadedInstrumentHostsForClose;
        /// [Message thread] Name of the next instrument plugin to close (empty when none).
        std::function<juce::String()> nextLoadedInstrumentNameForClose;
        /// [Message thread] Unload one instrument plugin. `StillHeld` means it was not released.
        std::function<project_close::InstrumentCloseUnloadStep(juce::String& nameOut)> unloadNextInstrumentHostForClose;
        /// [Message thread] Destroy host shells and controllers after every plugin is unloaded.
        std::function<void()> discardInstrumentControllersAfterClose;
        /// [Message thread] Fired after a standalone close installed an empty session (File > New).
        std::function<void()> onStandaloneProjectCloseFinished;
    };

    ProjectIoCoordinator(Transport& transport,
                           Session& session,
                           juce::AudioDeviceManager& deviceManager,
                           PluginInsertHost& pluginHost,
                           PlaybackEngine& playbackEngine,
                           Callbacks callbacks);

    ~ProjectIoCoordinator() override;

    void saveProject();
    void loadProject();
    /// [Message thread] File > New. The unsaved-changes question runs first. The staged close then
    /// leaves one empty audio track and Stereo Out.
    void newProject();

    // ---------------------------------------------------------------------
    // Staged project load (progress + responsiveness)
    // ---------------------------------------------------------------------
    // One load is a fixed sequence of UNITS: parse + decode the audio material (background
    // thread), close the previous project one plugin at a time, replace the session model,
    // restore one instrument runtime per unit, orphan lanes / MIDI content controllers + UI
    // refresh, import one insert chain per unit, finalize. The
    // Interactive drive runs one unit per message-loop turn behind a modal progress window (the
    // window and the main window paint between units; plug-in instantiation itself still blocks
    // for its own duration); the Synchronous drive runs the same units in one call (stability
    // scenarios keep their "load returns loaded" contract). Session edits, transport start, save,
    // autosave and a second load are refused while `isLoadInProgress()`; the dirty flag reads
    // false (the on-disk file is authoritative); window close is safe (pending units check the
    // lifetime guard and the load generation).
    enum class LoadDrive
    {
        Interactive, ///< async units + progress window (the user's Open / command line / recovery)
        Synchronous, ///< same units, run to completion before returning (stability test mode)
    };

    /// [Message thread] Load `projectFile` directly (no chooser) — same pipeline as `loadProject`,
    /// so project-relative paths resolve identically. Used by the command-line ".dalproj" open path.
    /// Shows a non-fatal alert when the file is missing or unreadable. Drive: Synchronous while a
    /// `--stability-*` scenario runs, Interactive otherwise.
    void loadProjectFromFile(const juce::File& projectFile);
    void loadProjectFromFile(const juce::File& projectFile, LoadDrive drive);
    /// [Message thread] Like `loadProjectFromFile` (default drive) with a per-load continuation
    /// fired once the load finished or failed (after the gates are released). A refused start
    /// (load in progress, missing file, no device) fires `completion(false)` immediately.
    void loadProjectFromFileThen(const juce::File& projectFile, std::function<void(bool ok)> completion);

    /// [Message thread] True from the first load or standalone-close unit until the gates release.
    /// Save, Open, autosave, edits, Record and transport start stay refused for the whole job.
    [[nodiscard]] bool isLoadInProgress() const noexcept
    {
        return loadJob_ != nullptr || projectCloseActive_;
    }
    /// [Message thread] "phase | detail | fraction" of the running load (empty when idle). Diagnostics.
    [[nodiscard]] juce::String loadProgressTextForDiagnostics() const;
    /// [Message thread] PNG of the progress dialog as rendered (false when it is not showing).
    [[nodiscard]] bool captureLoadProgressWindowPng(const juce::File& png) const;
    /// [Message thread] Optional observer fired once per finished load (ok or failed), after the
    /// gates are released. Stability scenarios wait on it.
    void setOnProjectLoadFinished(std::function<void(bool ok)> fn) { onProjectLoadFinished_ = std::move(fn); }

    // ---------------------------------------------------------------------
    // Stability Slice 5: unsaved-work protection (dirty flag, prompts, autosave, recovery).
    // ---------------------------------------------------------------------

    /// [Message thread] Same as `saveProject`, but reports the outcome. `onDone(true)` runs after a
    /// successful write; `onDone(false)` after any failure or a cancelled Save As chooser.
    void saveProjectThen(std::function<void(bool saved)> onDone);

    /// [Message thread] True when the project differs from the last saved/loaded/startup state.
    /// Session-level edits are detected by snapshot-pointer comparison; instrument/plugin edits
    /// are flagged through `markProjectDirtyFromEdit`. Prefers false positives.
    [[nodiscard]] bool isProjectDirty() const noexcept;

    /// [Message thread] Capture the current state as "clean" (after new/load/save).
    void markProjectCleanNow() noexcept;

    /// [Message thread] Flag an instrument/plugin-side edit that does not swap the session snapshot.
    void markProjectDirtyFromEdit() noexcept;

    /// [Message thread] P1 acceptance correction (steering §18.3/§18.4): automatic metadata-only
    /// checkpoint of a newly PUBLISHED proxy generation into the main `.dalproj`. Writes only
    /// when the saved-generation guard passes (real saved project file, NO unsaved user edits
    /// since the last successful Save/load, on-disk SHA-256 unchanged since then); the write
    /// re-reads the last saved representation and replaces ONLY this track's proxy metadata —
    /// it can never capture live-session edits. Creates no undo entry, never fires
    /// `onSuccessfulUserSave` (no On Save recursion), never changes the dirty state. Returns
    /// true when the file was updated; false = refused/failed (logged; the caller keeps the
    /// metadata pending via `markProjectDirtyFromEdit`, and the next explicit Save persists it).
    /// `callerProvedSavedStatePairing` = the controller's first-generation proof (its runtime
    /// record of the last saved blob's revision equals the publication revision, and
    /// `metadata.primaryStateRevisionAtSave` is already stamped accordingly). When false, the
    /// transaction preserves the stamp in the saved file, or refuses without a prior proxy block.
    [[nodiscard]] bool persistPublishedProxyMetadataIfSafe(TrackId trackId,
                                                           const ProjectFileProxyMetadataV20& metadata,
                                                           bool callerProvedSavedStatePairing);

    enum class UnsavedGuardKind
    {
        LoadProject,
        QuitApp,
        Export,
        NewProject,
    };

    /// [Message thread] If the project is clean, runs `proceed` immediately. Otherwise shows the
    /// three-button prompt ("Save and X" / "X Without Saving" / "Cancel"). "Save and X" continues
    /// only after a successful save; "X Without Saving" writes an autosave first, then continues.
    void confirmUnsavedChangesThen(UnsavedGuardKind kind, std::function<void()> proceed);

    /// [Message thread] Quit interception. Returns true when quit must wait: the unsaved-changes
    /// prompt is up, or the staged close job is running (it calls `JUCEApplication::quit` when the
    /// plugins are gone). Returns false only when no window work can start and the caller may quit
    /// immediately. A second call while a close or load is running does not start another job.
    [[nodiscard]] bool interceptQuitForUnsavedChanges();

    /// [Message thread] Write an autosave snapshot if the project is dirty. Never changes the
    /// user's normal project path. Failure is logged, not surfaced.
    void writeAutosaveIfDirty(const juce::String& reason);

    /// [Message thread, startup] Offer to recover an existing autosave. When a command-line
    /// ".dalproj" open is already queued, the prompt is skipped (breadcrumb only).
    void offerAutosaveRecoveryOnStartup(bool commandLineProjectOpenQueued);

    // ---------------------------------------------------------------------
    // Stability C5: periodic autosave + recovery certification.
    // ---------------------------------------------------------------------

    /// [Message thread] Optional provider consulted by the periodic autosave tick. Return a short
    /// non-empty reason (e.g. "recording") to block the tick; it is logged and retried next tick.
    void setAutosaveBlockReasonProvider(std::function<juce::String()> provider) noexcept
    {
        getAutosaveBlockReason_ = std::move(provider);
    }

    /// [Message thread, stability test only] Write an autosave immediately, bypassing the periodic
    /// timer (the dirty/blocked policy still applies). False + reason on any failure or skip.
    bool forceAutosaveNowForStabilityTest(juce::String& failReasonOut);

    /// [Message thread, stability test only] Run the same steps as the recovery prompt's "Recover"
    /// button (load autosave, clear save path, mark dirty) without showing any prompt.
    bool recoverAutosaveNowForStabilityTest(juce::String& failReasonOut);

    /// [Message thread] Where the next autosave for the current project would be written.
    [[nodiscard]] juce::File getCurrentAutosavePathForDiagnostics() const;

    /// The %APPDATA% pointer file recording the most recent autosave location.
    [[nodiscard]] static juce::File getAutosavePointerPathForDiagnostics();

private:
    void timerCallback() override;

    // Staged load (see the public section). `LoadJob` and the progress window live in the .cpp.
    struct LoadJob;
    struct ProjectCloseRun;
    class LoadProgressWindow;
    void projectClose_startStandalone(int afterwards);
    /// One close step. True when the close has finished (the load job may advance, or the
    /// standalone job has already torn the window down).
    bool projectClose_runStep();
    void projectClose_schedule();
    void projectClose_setProgress(const juce::String& phase, const juce::String& detail, double fraction);
    bool projectClose_announce(const juce::String& phase, const juce::String& detail, double fraction);
    void projectClose_noteBlock(const juce::String& label, double elapsedMs);
    void projectClose_showWindow(const juce::String& title);
    void projectClose_finishStandalone();
    [[nodiscard]] bool projectClose_isInteractive() const noexcept;
    void loadJob_start(const juce::File& projectFile, LoadDrive drive, std::function<void(bool ok)> completion);
    /// Runs the next unit; Interactive: schedules the following unit on a short timer so the message
    /// loop paints in between; Synchronous: the caller loops.
    void loadJob_runNextUnit();
    void loadJob_scheduleNextUnit();
    void loadJob_setProgress(const juce::String& phase, const juce::String& detail, double fraction);
    /// Final common exit: releases the gate + progress window, logs, optional error alert, observer.
    void loadJob_finish(bool ok, const juce::String& errorBody);
    /// One activation of the main window. No-op in stability mode and when no callback is wired.
    void activateMainWindowForUserAttention();
    /// Load alert centred on the main window. Caller activates first when the open was user-initiated,
    /// so this box is created after that and is not covered by it.
    void showLoadMessageAsync(juce::MessageBoxIconType icon, const juce::String& title, const juce::String& message);
    std::unique_ptr<LoadJob> loadJob_;
    std::unique_ptr<ProjectCloseRun> projectCloseRun_;
    bool projectCloseActive_ = false;
    std::unique_ptr<LoadProgressWindow> loadProgressWindow_;
    std::function<void(bool ok)> onProjectLoadFinished_;
    std::uint64_t loadJobSerialCounter_ = 0;

    /// Returns non-empty skip/block reason when the periodic tick must not autosave right now.
    [[nodiscard]] juce::String periodicAutosaveBlockReason() const;
    /// Shared autosave writer; returns ok/failure and logs everything to autosave-diag.log.
    juce::Result writeAutosaveNow(const juce::String& reason);
    void launchLoadProjectChooser();
    [[nodiscard]] juce::File resolveAutosaveTargetFile() const;
    void deleteAutosaveArtifactsAfterSuccessfulSave();
    /// Record the current project file's on-disk SHA-256 (empty when unsaved/unreadable).
    /// Called after every successful user Save (normal + first-time Save As) and load; the
    /// metadata checkpoint refreshes it itself after a successful atomic replace.
    void refreshKnownProjectDiskIdentity();

    /// [Message thread] P1 first-generation pairing: after every FULL user Save attempt
    /// (normal Save and Save As — never autosave), tell each instrument controller whether the
    /// blob its DTO build just captured actually reached the main `.dalproj` (promote the
    /// pairing candidate) or not (invalidate the association).
    void noteMainProjectSaveOutcomeForInstrumentControllers(bool savedOk);
    Transport& transport_;
    Session& session_;
    juce::AudioDeviceManager& deviceManager_;
    PluginInsertHost& pluginHost_;
    PlaybackEngine& playbackEngine_;
    Callbacks callbacks_;
    /// Stability Slice 4: FileChooser completions check this before touching the coordinator.
    mini_daw::AsyncLifetimeOwnerToken asyncLifetime_;

    /// Stability Slice 5: snapshot pointer captured at the last clean point (new/load/save).
    /// Session snapshots are immutable, so any session mutation swaps the pointer.
    std::shared_ptr<const SessionSnapshot> cleanSessionSnapshot_;
    /// Instrument/plugin edits do not swap the session snapshot; they set this flag instead.
    bool instrumentOrPluginEditsSinceClean_ = false;
    /// P1 acceptance correction: SHA-256 of the main `.dalproj` as written/read by the last
    /// successful Save/load/metadata-checkpoint. Empty = unknown (checkpoint refuses). Detects
    /// external modification/replacement before an automatic metadata checkpoint may write.
    juce::String knownProjectDiskIdentity_;

    /// Stability C5: app-level block states (recording, count-in, ...) for the periodic tick.
    std::function<juce::String()> getAutosaveBlockReason_;

    /// Autosave polish: adaptive periodic schedule. 0 = no autosave scheduled (project clean or
    /// dirty state not yet observed by a tick). The timer still ticks every minute; a write only
    /// happens once this due time (juce::Time::currentTimeMillis) has passed.
    juce::int64 nextPeriodicAutosaveDueMs_ = 0;
    /// Duration of the most recent successful autosave write (drives the next interval); -1 = none.
    int lastAutosaveElapsedMs_ = -1;
};

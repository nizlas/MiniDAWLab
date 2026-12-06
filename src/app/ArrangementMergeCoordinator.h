#pragma once

// =============================================================================
// ArrangementMergeCoordinator — the "Merge events" command and the arrangement event context menu
// =============================================================================
//
// ROLE IN THE ARCHITECTURE
//   App-layer owner of the command. A right-click on an arrangement event (the lanes keep a
//   multi-selection that contains the clicked event) opens `showEventContextMenu`; its "Merge
//   events" item is enabled only for a valid selection and otherwise names the reason. The rules
//   live in `arrangement_merge` (ArrangementEventMerge.h); this class adds the session, files,
//   the worker thread and the undo step.
//
// FLOW
//   MIDI  [message thread]: validate → build + verify the merged clip → one undo step
//         "Merge events" that replaces the selected clips on their controller.
//   Audio [message thread → worker → message thread]: validate (the project must have been saved,
//         like recording and import) → copy the lane → a worker renders the clip-level audio,
//         writes a 32-bit float WAV under the project's `Audio/` folder (temporary name, renamed
//         when complete) and decodes it back → the message thread checks that the session still
//         holds the same events and no new overlap, then publishes one undo step "Merge events"
//         (`Session::tryReplacePlacedClipsWithPlacement`, one snapshot publish). Until then the
//         model, selection, dirty flag and undo stack are untouched.
//   Failure, cancel or a stale result deletes only the files this command wrote; source files are
//   never changed or deleted. A published merged file is never deleted (undo / redo, save).
//
// THREADING
//   One worker at a time. It reads only its own copy of the lane (immutable shared material) and
//   writes only its own new files; it never touches `Session` or UI. Its result reaches the
//   message thread through `juce::MessageManager::callAsync`, guarded by a lifetime token and a
//   job serial. The destructor cancels and joins the worker.
// =============================================================================

#include <JuceHeader.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include "app/ArrangementEventMerge.h"
#include "domain/SessionHistory.h"
#include "util/AsyncLifetimeToken.h"

class AudioClip;
class InstrumentTrackController;
class Session;
class TrackLanesView;

class ArrangementMergeCoordinator
{
public:
    struct Callbacks
    {
        /// Recording, count-in or a staged project load: no arrangement edit may start.
        std::function<bool()> isEditBlocked;
        std::function<void(const juce::String& label, std::function<bool()> mutator)> executeUndoableArrangementEdit;
        std::function<InstrumentTrackController*(TrackId)> getMidiClipControllerForTrack;
        std::function<void(ArrangementSelectionUndoSides)> noteArrangementSelectionUndo;
        /// Viewport, lanes, instrument rows, ruler and Inspector after a published merge.
        std::function<void()> refreshAfterEdit;
        /// Asynchronous message to the user (an alert in the app; captured by tests).
        std::function<void(const juce::String& title, const juce::String& message)> showMessage;
        /// MIDI merge only, inside the undo step right after the clips were replaced: an open MIDI
        /// editor showing one of `oldIds` re-binds to `newId` (MidiEditorPresenter).
        std::function<void(TrackId, const std::vector<std::uint64_t>& oldIds, std::uint64_t newId)> onMidiClipsReplaced;
    };

    /// Menu text and state of "Merge events" for the current arrangement selection.
    struct MenuState
    {
        bool enabled = false;
        juce::String text;
    };

    ArrangementMergeCoordinator(Session& session, TrackLanesView& trackLanesView, Callbacks callbacks);
    ~ArrangementMergeCoordinator();

    ArrangementMergeCoordinator(const ArrangementMergeCoordinator&) = delete;
    ArrangementMergeCoordinator& operator=(const ArrangementMergeCoordinator&) = delete;

    /// [Message thread] Context menu for a right-clicked arrangement event, at the mouse.
    void showEventContextMenu();
    [[nodiscard]] MenuState mergeMenuState();
    /// [Message thread] The command on the current arrangement selection.
    void mergeSelectedEvents();
    [[nodiscard]] bool isMergeInProgress() const noexcept;

    /// Tests: wait for a running audio merge (at most `timeoutMs`) and deliver its result on the
    /// calling (message) thread instead of through `callAsync`. Returns false on timeout.
    bool finishPendingMergeForTests(int timeoutMs);

private:
    struct AudioJob;
    struct AudioJobResult
    {
        bool ok = false;
        juce::String error;
        juce::File file;
        std::shared_ptr<const AudioClip> material;
    };

    void mergeMidiSelection(const arrangement_merge::MergeTarget& target);
    void startAudioMerge(const arrangement_merge::MergeTarget& target);
    void deliverAudioResult(std::uint64_t serial);
    void publishAudioMerge(const AudioJob& job, const AudioJobResult& result);
    [[nodiscard]] arrangement_merge::SelectionCheck checkCurrentSelection();
    void message(const juce::String& text) const;
    void joinWorker();

    Session& session_;
    TrackLanesView& trackLanesView_;
    Callbacks callbacks_;

    std::unique_ptr<AudioJob> job_;
    std::thread worker_;
    std::atomic<bool> cancel_ { false };
    std::uint64_t nextSerial_ = 1;
    mutable std::mutex resultMutex_;
    std::optional<std::pair<std::uint64_t, AudioJobResult>> pendingResult_;
    mini_daw::AsyncLifetimeOwnerToken lifetime_;
};

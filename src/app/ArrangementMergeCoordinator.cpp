#include "app/ArrangementMergeCoordinator.h"

#include "domain/AudioClip.h"
#include "domain/PlacedClip.h"
#include "domain/Session.h"
#include "domain/SessionSnapshot.h"
#include "domain/Track.h"
#include "instruments/InstrumentTrackController.h"
#include "io/AudioFileLoader.h"
#include "io/ProjectAudioImport.h"
#include "ui/ArrangementGroupMove.h"
#include "ui/TrackLanesView.h"

#include <chrono>
#include <cstring>
#include <unordered_set>

namespace
{
    constexpr const char* kMergeLabel = "Merge events";
    constexpr int kMergeMenuItemId = 1;

    [[nodiscard]] ArrangementEventSelectionRef toSelectionRef(const ArrangementEventKind kind,
                                                              const TrackId trackId,
                                                              const std::uint64_t eventId) noexcept
    {
        ArrangementEventSelectionRef ref;
        ref.kind = kind == ArrangementEventKind::MidiClip ? ArrangementEventSelectionKind::MidiClip
                                                          : ArrangementEventSelectionKind::AudioClip;
        ref.trackId = trackId;
        ref.eventId = eventId;
        return ref;
    }

    [[nodiscard]] std::vector<const InstrumentMidiClip*> clipStackOf(const InstrumentTrackController& controller)
    {
        std::vector<const InstrumentMidiClip*> stack;
        for (const auto& c : controller.getClips())
        {
            stack.push_back(c.get());
        }
        return stack;
    }

    /// The audible-event values that must still be the same when an audio result is published.
    struct CapturedAudioEvent
    {
        PlacedClipId id = kInvalidPlacedClipId;
        std::shared_ptr<const AudioClip> material;
        std::int64_t start = 0;
        std::int64_t leftTrim = 0;
        std::int64_t length = 0;
        float gainDb = 0.0f;
        std::int64_t fadeIn = 0;
        std::int64_t fadeOut = 0;
        friend bool operator==(const CapturedAudioEvent& a, const CapturedAudioEvent& b) noexcept
        {
            return a.id == b.id && a.material == b.material && a.start == b.start && a.leftTrim == b.leftTrim
                   && a.length == b.length && a.gainDb == b.gainDb && a.fadeIn == b.fadeIn && a.fadeOut == b.fadeOut;
        }
    };

    [[nodiscard]] std::vector<CapturedAudioEvent> captureSelectedAudioEvents(const Track& track,
                                                                            const std::vector<std::uint64_t>& ids)
    {
        const std::unordered_set<std::uint64_t> wanted(ids.begin(), ids.end());
        std::vector<CapturedAudioEvent> out;
        for (const PlacedClip& p : track.getPlacedClips())
        {
            if (wanted.count(p.getId()) > 0)
            {
                out.push_back({ p.getId(), p.getMaterial(), p.getStartSample(), p.getLeftTrimSamples(),
                                p.getEffectiveLengthSamples(), p.getEventGainDb(), p.getFadeInSamples(),
                                p.getFadeOutSamples() });
            }
        }
        std::sort(out.begin(), out.end(),
                  [](const CapturedAudioEvent& a, const CapturedAudioEvent& b) { return a.id < b.id; });
        return out;
    }

    /// `merged_<date>_<time>.wav`, then `_1`, `_2` … — never an existing file.
    [[nodiscard]] juce::File uniqueMergedWavIn(const juce::File& audioDir)
    {
        const juce::String stem = "merged_" + juce::Time::getCurrentTime().formatted("%Y%m%d_%H%M%S");
        juce::File f = audioDir.getChildFile(stem + ".wav");
        for (int i = 1; f.exists() && i < 10000; ++i)
        {
            f = audioDir.getChildFile(stem + "_" + juce::String(i) + ".wav");
        }
        return f.exists() ? juce::File{} : f;
    }

    /// [Worker] Write `audio` as a 32-bit float WAV to `temp`. False on any I/O failure.
    [[nodiscard]] juce::Result writeFloatWav(const juce::File& temp, const juce::AudioBuffer<float>& audio, const double sr)
    {
        auto stream = std::make_unique<juce::FileOutputStream>(temp);
        if (stream->failedToOpen())
        {
            return juce::Result::fail("Could not create " + temp.getFullPathName());
        }
        juce::WavAudioFormat wav;
        std::unique_ptr<juce::AudioFormatWriter> writer(
            wav.createWriterFor(stream.get(), sr, (unsigned int)audio.getNumChannels(), 32, {}, 0));
        if (writer == nullptr)
        {
            return juce::Result::fail("This build cannot write a 32-bit float WAV file.");
        }
        (void)stream.release(); // the writer owns (and closes) the stream from here on
        if (!writer->isFloatingPoint())
        {
            return juce::Result::fail("This build cannot write a 32-bit float WAV file.");
        }
        if (!writer->writeFromAudioSampleBuffer(audio, 0, audio.getNumSamples()))
        {
            return juce::Result::fail("Could not write " + temp.getFullPathName());
        }
        writer.reset(); // flushes the header and closes the file
        return juce::Result::ok();
    }

    [[nodiscard]] bool sameSamples(const juce::AudioBuffer<float>& a, const juce::AudioBuffer<float>& b) noexcept
    {
        if (a.getNumChannels() != b.getNumChannels() || a.getNumSamples() != b.getNumSamples())
        {
            return false;
        }
        for (int ch = 0; ch < a.getNumChannels(); ++ch)
        {
            if (std::memcmp(a.getReadPointer(ch), b.getReadPointer(ch), sizeof(float) * (size_t)a.getNumSamples()) != 0)
            {
                return false;
            }
        }
        return true;
    }
} // namespace

struct ArrangementMergeCoordinator::AudioJob
{
    std::uint64_t serial = 0;
    arrangement_merge::MergeTarget target;
    arrangement_merge::AudioRenderInput input;
    std::vector<CapturedAudioEvent> captured;
    juce::File projectFolder;
    juce::File audioDir;
    double sampleRate = 48000.0;
    juce::String displayName;
};

ArrangementMergeCoordinator::ArrangementMergeCoordinator(Session& session,
                                                         TrackLanesView& trackLanesView,
                                                         Callbacks callbacks)
    : session_(session)
    , trackLanesView_(trackLanesView)
    , callbacks_(std::move(callbacks))
{
}

ArrangementMergeCoordinator::~ArrangementMergeCoordinator()
{
    cancel_.store(true, std::memory_order_relaxed);
    joinWorker();
    // A finished but undelivered result owns a file nothing references: remove it.
    std::lock_guard<std::mutex> lock(resultMutex_);
    if (pendingResult_.has_value() && pendingResult_->second.file != juce::File{})
    {
        (void)pendingResult_->second.file.deleteFile();
    }
}

void ArrangementMergeCoordinator::joinWorker()
{
    if (worker_.joinable())
    {
        worker_.join();
    }
}

bool ArrangementMergeCoordinator::isMergeInProgress() const noexcept
{
    return job_ != nullptr;
}

void ArrangementMergeCoordinator::message(const juce::String& text) const
{
    if (callbacks_.showMessage)
    {
        callbacks_.showMessage(kMergeLabel, text);
    }
}

arrangement_merge::SelectionCheck ArrangementMergeCoordinator::checkCurrentSelection()
{
    std::vector<ArrangementEventId> selection;
    trackLanesView_.copyArrangementEventSelection(selection);
    arrangement_merge::SelectionCheck check = arrangement_merge::checkSelectionShape(selection);
    if (!check.ok)
    {
        return check;
    }
    if (callbacks_.isEditBlocked && callbacks_.isEditBlocked())
    {
        check.ok = false;
        check.reason = "not while recording or loading";
        return check;
    }
    if (isMergeInProgress())
    {
        check.ok = false;
        check.reason = "a merge is in progress";
        return check;
    }
    if (check.target.kind == ArrangementEventKind::AudioClip)
    {
        const std::shared_ptr<const SessionSnapshot> snap = session_.loadSessionSnapshotForAudioThread();
        const int trackIndex = snap != nullptr ? snap->findTrackIndexById(check.target.trackId) : -1;
        if (trackIndex < 0)
        {
            check.ok = false;
            check.reason = "the selection changed";
            return check;
        }
        check = arrangement_merge::checkAudioTarget(snap->getTrack(trackIndex), std::move(check));
        if (check.ok && !session_.hasKnownProjectFile())
        {
            // Like recording and import: a new audio file needs the project's Audio folder.
            check.ok = false;
            check.reason = "save the project first";
        }
        return check;
    }
    InstrumentTrackController* const controller = callbacks_.getMidiClipControllerForTrack
                                                      ? callbacks_.getMidiClipControllerForTrack(check.target.trackId)
                                                      : nullptr;
    if (controller == nullptr)
    {
        check.ok = false;
        check.reason = "the selection changed";
        return check;
    }
    return arrangement_merge::checkMidiTarget(clipStackOf(*controller), std::move(check));
}

ArrangementMergeCoordinator::MenuState ArrangementMergeCoordinator::mergeMenuState()
{
    const arrangement_merge::SelectionCheck check = checkCurrentSelection();
    MenuState state;
    state.enabled = check.ok;
    state.text = check.ok ? juce::String(kMergeLabel) : juce::String(kMergeLabel) + " (" + check.reason + ")";
    return state;
}

void ArrangementMergeCoordinator::showEventContextMenu()
{
    const MenuState state = mergeMenuState();
    juce::PopupMenu menu;
    juce::PopupMenu::Item item;
    item.itemID = kMergeMenuItemId;
    item.text = state.text;
    item.isEnabled = state.enabled;
    menu.addItem(item);
    const mini_daw::AsyncCallbackGuard guard = lifetime_.guard();
    menu.showMenuAsync(juce::PopupMenu::Options().withMousePosition(), [this, guard](const int result) {
        if (guard.isAlive() && result == kMergeMenuItemId)
        {
            mergeSelectedEvents();
        }
    });
}

void ArrangementMergeCoordinator::mergeSelectedEvents()
{
    const arrangement_merge::SelectionCheck check = checkCurrentSelection();
    if (!check.ok)
    {
        message("Nothing was merged: " + check.reason + ".");
        return;
    }
    if (check.target.kind == ArrangementEventKind::MidiClip)
    {
        mergeMidiSelection(check.target);
    }
    else
    {
        startAudioMerge(check.target);
    }
}

void ArrangementMergeCoordinator::mergeMidiSelection(const arrangement_merge::MergeTarget& target)
{
    InstrumentTrackController* const controller = callbacks_.getMidiClipControllerForTrack(target.trackId);
    if (controller == nullptr || !callbacks_.executeUndoableArrangementEdit)
    {
        return;
    }
    int outputChannel = kTrackMidiOutputChannelAny;
    if (const auto snap = session_.loadSessionSnapshotForAudioThread())
    {
        const int trackIndex = snap->findTrackIndexById(target.trackId);
        if (trackIndex >= 0)
        {
            outputChannel = snap->getTrack(trackIndex).getMidiOutputChannel();
        }
    }
    arrangement_merge::MidiMergeResult built = arrangement_merge::buildMergedMidiClip(
        clipStackOf(*controller), target, controller->getTimelineSampleRate(), outputChannel);
    if (!built.ok)
    {
        message(built.reason);
        return;
    }
    callbacks_.executeUndoableArrangementEdit(kMergeLabel, [this, target, built]() -> bool {
        InstrumentTrackController* const ctl = callbacks_.getMidiClipControllerForTrack(target.trackId);
        if (ctl == nullptr)
        {
            return false;
        }
        const InstrumentMidiClipId newId
            = ctl->replaceInstrumentMidiClipsWithMergedClip(target.eventIds, built.merged, built.insertIndexAfterRemoval);
        if (newId == 0)
        {
            return false;
        }
        if (callbacks_.onMidiClipsReplaced)
        {
            callbacks_.onMidiClipsReplaced(target.trackId, target.eventIds, newId);
        }
        if (callbacks_.noteArrangementSelectionUndo)
        {
            ArrangementSelectionUndoSides sides;
            for (const std::uint64_t id : target.eventIds)
            {
                sides.before.push_back(toSelectionRef(ArrangementEventKind::MidiClip, target.trackId, id));
            }
            sides.after.push_back(toSelectionRef(ArrangementEventKind::MidiClip, target.trackId, newId));
            callbacks_.noteArrangementSelectionUndo(std::move(sides));
        }
        trackLanesView_.setArrangementEventSelection(
            { ArrangementEventId{ ArrangementEventKind::MidiClip, target.trackId, newId } });
        if (callbacks_.refreshAfterEdit)
        {
            callbacks_.refreshAfterEdit();
        }
        return true;
    });
}

void ArrangementMergeCoordinator::startAudioMerge(const arrangement_merge::MergeTarget& target)
{
    const std::shared_ptr<const SessionSnapshot> snap = session_.loadSessionSnapshotForAudioThread();
    const int trackIndex = snap != nullptr ? snap->findTrackIndexById(target.trackId) : -1;
    if (trackIndex < 0)
    {
        return;
    }
    const Track& track = snap->getTrack(trackIndex);

    auto job = std::make_unique<AudioJob>();
    job->serial = nextSerial_++;
    job->target = target;
    job->input.lane = track.getPlacedClips();
    job->input.startSamples = target.startSamples;
    job->input.endExclusiveSamples = target.endExclusiveSamples;
    job->input.numChannels = arrangement_merge::mergedAudioChannelCount(track, target);
    job->captured = captureSelectedAudioEvents(track, target.eventIds);
    job->projectFolder = session_.getCurrentProjectFolder();
    job->audioDir = mini_daw::getProjectAudioDir(job->projectFolder);
    const CapturedAudioEvent* earliest = nullptr;
    for (const CapturedAudioEvent& e : job->captured)
    {
        if (earliest == nullptr || e.start < earliest->start)
        {
            earliest = &e;
        }
    }
    if (earliest == nullptr || earliest->material == nullptr)
    {
        return;
    }
    // Every material was decoded at the device rate (the loader does not resample), so the
    // merged file uses the rate of the material it replaces.
    job->sampleRate = earliest->material->getSourceSampleRate();
    for (const PlacedClip& p : track.getPlacedClips())
    {
        if (p.getId() == earliest->id)
        {
            job->displayName = p.getDisplayName();
        }
    }

    joinWorker(); // a previous worker has delivered its result already; reap the thread
    cancel_.store(false, std::memory_order_relaxed);
    const std::uint64_t serial = job->serial;
    const AudioJob* const jobForWorker = job.get();
    job_ = std::move(job);
    const mini_daw::AsyncCallbackGuard guard = lifetime_.guard();

    worker_ = std::thread([this, jobForWorker, serial, guard]() {
        AudioJobResult result;
        const juce::File temp = jobForWorker->audioDir.getChildFile(".merge_" + juce::String((juce::int64)serial) + "_"
                                                                    + juce::String(juce::Random::getSystemRandom().nextInt64())
                                                                    + ".wav.part");
        const auto fail = [&](const juce::String& why) {
            (void)temp.deleteFile();
            if (result.file != juce::File{})
            {
                (void)result.file.deleteFile();
            }
            result = AudioJobResult{};
            result.error = why;
        };
        const juce::AudioBuffer<float> audio = arrangement_merge::renderMergedAudio(jobForWorker->input, &cancel_);
        if (audio.getNumSamples() == 0)
        {
            fail(cancel_.load() ? "The merge was cancelled." : "The merged audio could not be rendered.");
        }
        else if (!jobForWorker->audioDir.isDirectory() && !jobForWorker->audioDir.createDirectory().wasOk())
        {
            fail("Could not create the project's Audio folder:\n" + jobForWorker->audioDir.getFullPathName());
        }
        else if (const juce::Result written = writeFloatWav(temp, audio, jobForWorker->sampleRate); written.failed())
        {
            fail(written.getErrorMessage());
        }
        else
        {
            const juce::File finalFile = uniqueMergedWavIn(jobForWorker->audioDir);
            if (finalFile == juce::File{} || !temp.moveFileTo(finalFile))
            {
                fail("Could not name the merged audio file in:\n" + jobForWorker->audioDir.getFullPathName());
            }
            else
            {
                result.file = finalFile;
                std::unique_ptr<AudioClip> decoded;
                const juce::Result loaded = AudioFileLoader::loadFromFile(finalFile, jobForWorker->sampleRate, decoded);
                if (loaded.failed() || decoded == nullptr)
                {
                    fail("The merged audio file could not be read back: " + loaded.getErrorMessage());
                }
                else if (!sameSamples(decoded->getAudio(), audio))
                {
                    fail("The merged audio file did not read back sample for sample.");
                }
                else
                {
                    result.ok = true;
                    result.material = std::shared_ptr<const AudioClip>(std::move(decoded));
                }
            }
        }
        {
            std::lock_guard<std::mutex> lock(resultMutex_);
            pendingResult_ = std::make_pair(serial, std::move(result));
        }
        juce::MessageManager::callAsync([this, guard, serial]() {
            if (guard.isAlive())
            {
                deliverAudioResult(serial);
            }
        });
    });
}

bool ArrangementMergeCoordinator::finishPendingMergeForTests(const int timeoutMs)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (job_ != nullptr)
    {
        std::optional<std::uint64_t> ready;
        {
            std::lock_guard<std::mutex> lock(resultMutex_);
            if (pendingResult_.has_value())
            {
                ready = pendingResult_->first;
            }
        }
        if (ready.has_value())
        {
            deliverAudioResult(*ready);
            return true;
        }
        if (std::chrono::steady_clock::now() > until)
        {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

void ArrangementMergeCoordinator::deliverAudioResult(const std::uint64_t serial)
{
    std::optional<AudioJobResult> result;
    {
        std::lock_guard<std::mutex> lock(resultMutex_);
        if (pendingResult_.has_value() && pendingResult_->first == serial)
        {
            result = std::move(pendingResult_->second);
            pendingResult_.reset();
        }
    }
    if (!result.has_value() || job_ == nullptr || job_->serial != serial)
    {
        return; // delivered already (tests deliver directly; the queued callback then finds nothing)
    }
    joinWorker();
    const std::unique_ptr<AudioJob> job = std::move(job_);
    if (!result->ok)
    {
        message(result->error + "\nNothing was merged.");
        return;
    }
    publishAudioMerge(*job, *result);
}

void ArrangementMergeCoordinator::publishAudioMerge(const AudioJob& job, const AudioJobResult& result)
{
    // The session may have changed while the worker ran: publish only onto the same events.
    bool stillValid = !(callbacks_.isEditBlocked && callbacks_.isEditBlocked())
                      && session_.getCurrentProjectFolder() == job.projectFolder;
    if (stillValid)
    {
        const std::shared_ptr<const SessionSnapshot> snap = session_.loadSessionSnapshotForAudioThread();
        const int trackIndex = snap != nullptr ? snap->findTrackIndexById(job.target.trackId) : -1;
        stillValid = trackIndex >= 0
                     && captureSelectedAudioEvents(snap->getTrack(trackIndex), job.target.eventIds) == job.captured;
        if (stillValid)
        {
            arrangement_merge::SelectionCheck recheck;
            recheck.ok = true;
            recheck.target = job.target;
            recheck = arrangement_merge::checkAudioTarget(snap->getTrack(trackIndex), std::move(recheck));
            stillValid = recheck.ok && recheck.target.startSamples == job.target.startSamples
                         && recheck.target.endExclusiveSamples == job.target.endExclusiveSamples;
        }
    }
    bool published = false;
    if (stillValid && callbacks_.executeUndoableArrangementEdit)
    {
        callbacks_.executeUndoableArrangementEdit(kMergeLabel, [this, &job, &result, &published]() -> bool {
            Session::AudioClipPastePlacement placement;
            placement.material = result.material;
            placement.startSampleOnTimeline = job.target.startSamples;
            placement.leftTrimSamples = 0;
            placement.visibleLengthSamples = job.target.endExclusiveSamples - job.target.startSamples;
            placement.materialWindowStartSamples = 0;
            placement.materialWindowEndExclusiveSamples = placement.visibleLengthSamples;
            placement.displayName = job.displayName;
            placement.destTrackId = job.target.trackId;
            std::vector<std::pair<TrackId, PlacedClipId>> removed;
            for (const std::uint64_t id : job.target.eventIds)
            {
                removed.emplace_back(job.target.trackId, (PlacedClipId)id);
            }
            const PlacedClipId newId = session_.tryReplacePlacedClipsWithPlacement(removed, placement);
            if (newId == kInvalidPlacedClipId)
            {
                return false;
            }
            if (callbacks_.noteArrangementSelectionUndo)
            {
                ArrangementSelectionUndoSides sides;
                for (const std::uint64_t id : job.target.eventIds)
                {
                    sides.before.push_back(toSelectionRef(ArrangementEventKind::AudioClip, job.target.trackId, id));
                }
                sides.after.push_back(toSelectionRef(ArrangementEventKind::AudioClip, job.target.trackId, newId));
                callbacks_.noteArrangementSelectionUndo(std::move(sides));
            }
            trackLanesView_.syncTracksFromSession();
            trackLanesView_.setArrangementEventSelection(
                { ArrangementEventId{ ArrangementEventKind::AudioClip, job.target.trackId, newId } });
            if (callbacks_.refreshAfterEdit)
            {
                callbacks_.refreshAfterEdit();
            }
            published = true;
            return true;
        });
    }
    if (!published)
    {
        // Nothing references the new file: remove it so a refused merge leaves no trace.
        (void)result.file.deleteFile();
        message(stillValid ? juce::String("The merge could not be applied. Nothing was merged.")
                           : juce::String("The events changed while merging. Nothing was merged."));
    }
}

// =============================================================================
// EventMergeFocusedTests — "Merge events" through the production command
// =============================================================================
//
// Drives `ArrangementMergeCoordinator` with the real `TrackLanesView` selection, the real lanes'
// right-click handling, the real `UndoRedoCoordinator`, real instrument / MIDI controllers and a
// saved temp project on disk (its Audio folder, WAV files, save + reload). No audio device: audio
// parity uses the production strip renderer, MIDI parity the production render bake.
// =============================================================================

#include "app/ArrangementEventMerge.h"
#include "app/ArrangementMergeCoordinator.h"
#include "app/InstrumentMusicalUndoSnapshot.h"
#include "app/InstrumentRuntimeCoordinator.h"
#include "app/InstrumentTimelineRowCoordinator.h"
#include "app/UndoRedoCoordinator.h"
#include "audio/LatencySettingsStore.h"
#include "diagnostics/StabilityScenarioRunner.h"
#include "domain/ArrangementMusicalSnap.h"
#include "domain/AudioClip.h"
#include "domain/EventAmplitude.h"
#include "domain/Session.h"
#include "engine/PlaybackEngine.h"
#include "engine/PlaybackMixHelpers.h"
#include "engine/RecorderService.h"
#include "instruments/InstrumentTrackController.h"
#include "io/AudioFileLoader.h"
#include "io/InstrumentMidiClipExport.h"
#include "io/AudioWaveformCache.h"
#include "io/ProjectFile.h"
#include "plugins/ExperimentalInstrumentHost.h"
#include "plugins/PluginInsertHost.h"
#include "transport/Transport.h"
#include "ui/ClipWaveformView.h"
#include "ui/InspectorView.h"
#include "ui/TimelineViewportModel.h"
#include "ui/TrackHeaderView.h"
#include "ui/TrackLanesView.h"
#include "ui/experimental/ExperimentalMidiPattern.h"

#include <juce_gui_basics/juce_gui_basics.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <vector>

namespace
{
int failures = 0;
int checks = 0;

void expect(const bool ok, const char* what)
{
    ++checks;
    if (!ok)
    {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

constexpr double kRate = 48000.0;

juce::File freshDir(const char* name)
{
    const juce::File d = juce::File::getSpecialLocation(juce::File::tempDirectory)
                             .getChildFile("dal-event-merge-tests")
                             .getChildFile(name);
    (void)d.deleteRecursively();
    (void)d.createDirectory();
    return d;
}

juce::String sha256(const juce::File& f)
{
    juce::MemoryBlock mb;
    (void)f.loadFileAsData(mb);
    return juce::SHA256(mb).toHexString();
}

/// A deterministic test signal written as a 24-bit WAV (like a recording) and decoded the way a
/// project load decodes it.
std::shared_ptr<const AudioClip> writeSource(const juce::File& file, const int channels, const int length, const float freq)
{
    juce::AudioBuffer<float> b(channels, length);
    for (int ch = 0; ch < channels; ++ch)
    {
        for (int i = 0; i < length; ++i)
        {
            b.setSample(ch, i, 0.5f * std::sin((float)i * freq + (float)ch * 0.7f) + 0.001f * (float)(i % 97));
        }
    }
    {
        juce::WavAudioFormat wav;
        std::unique_ptr<juce::AudioFormatWriter> w(
            wav.createWriterFor(new juce::FileOutputStream(file), kRate, (unsigned)channels, 24, {}, 0));
        (void)w->writeFromAudioSampleBuffer(b, 0, length);
    }
    std::unique_ptr<AudioClip> clip;
    (void)AudioFileLoader::loadFromFile(file, kRate, clip);
    return std::shared_ptr<const AudioClip>(std::move(clip));
}

struct Harness
{
    static constexpr double kSpp = 100.0;
    static constexpr std::int64_t kExtent = 30000000;

    Session session;
    Transport transport;
    TimelineViewportModel viewport;
    juce::AudioDeviceManager deviceManager;
    RecorderService recorder;
    LatencySettingsStore latencyStore { deviceManager, freshDir("settings").getChildFile("latency.xml") };
    AudioWaveformCache waveformCache;
    PlaybackEngine engine;
    PluginInsertHost plugins;
    std::unique_ptr<UndoRedoCoordinator> undo;
    std::unique_ptr<InstrumentRuntimeCoordinator> runtime;
    std::unique_ptr<InspectorView> inspector;
    std::unique_ptr<TrackLanesView> lanes;
    std::unique_ptr<InstrumentTimelineRowCoordinator> rows;
    std::unique_ptr<ArrangementMergeCoordinator> merge;
    bool rowsReady = false;
    int dirtyMarks = 0;
    int menuRequests = 0;
    std::vector<juce::String> labels;
    std::vector<juce::String> messages;
    bool editBlocked = false;

    Harness()
        : engine(transport, session, nullptr, nullptr, nullptr)
    {
        viewport.setSamplesPerPixelIfUnset(kSpp);
        session.setArrangementExtentSamples(kExtent);
        inspector = std::make_unique<InspectorView>(session);
        lanes = std::make_unique<TrackLanesView>(session, transport, viewport, deviceManager, recorder, latencyStore,
                                                 waveformCache);
        runtime = std::make_unique<InstrumentRuntimeCoordinator>(
            session, engine,
            InstrumentRuntimeCoordinator::Callbacks { {}, [this] {
                                                         if (rowsReady && rows != nullptr)
                                                         {
                                                             rows->syncInstrumentTimelineRowAttachmentToSession();
                                                         }
                                                     } });

        UndoRedoCoordinator::Callbacks u;
        u.buildSortedInstrumentMusicalUndoSnapshot = [this] {
            const auto snap = session.loadSessionSnapshotForAudioThread();
            return mini_daw_app_transport::buildSortedInstrumentMusicalUndoSnapshot(
                *snap, mini_daw_app_transport::InstrumentMusicalUndoSnapshotCallbacks {
                           [this](const TrackId tid) { return runtime->getMidiClipControllerForTrack(tid); } });
        };
        u.stableSortInstrumentMusicalUndoVector = [](std::vector<ProjectFileExperimentalInstrumentTrackV1>& v) {
            mini_daw_app_transport::stableSortInstrumentMusicalUndoVector(v);
        };
        u.applyInstrumentMusicalUndoVectorToAllKeyedAndStaging
            = [this](const std::vector<ProjectFileExperimentalInstrumentTrackV1>& tracks) {
                  runtime->forEachInstrumentController(
                      [&](TrackId, InstrumentTrackController& ctl) { ctl.applyExperimentalInstrumentMusicalUndoBlock(tracks); });
              };
        u.markProjectDirty = [this] { ++dirtyMarks; };
        u.syncTracksFromSession = [this] { lanes->syncTracksFromSession(); };
        u.applyArrangementEventSelection = [this](const std::vector<ArrangementEventSelectionRef>& refs) {
            std::vector<ArrangementEventId> ids;
            for (const auto& r : refs)
            {
                ids.push_back({ r.kind == ArrangementEventSelectionKind::MidiClip ? ArrangementEventKind::MidiClip
                                                                                  : ArrangementEventKind::AudioClip,
                                r.trackId, r.eventId });
            }
            lanes->setArrangementEventSelection(ids);
        };
        undo = std::make_unique<UndoRedoCoordinator>(session, plugins, std::move(u));

        InstrumentTimelineRowCoordinator::Callbacks rc;
        rc.executeUndoableInstrumentEdit = [this](const juce::String& label, std::function<bool()> mutator) {
            undo->executeUndoableInstrumentEdit(label, std::move(mutator));
        };
        rc.clearAudioAndOtherInstrumentSelectionsForMidiTrack = [this](const TrackId keep) {
            lanes->clearAllPlacedClipSelections();
            runtime->forEachInstrumentController([&](const TrackId tid, InstrumentTrackController& ctl) {
                if (tid != keep)
                {
                    ctl.clearClipSelection();
                }
            });
        };
        rc.clearAllArrangementEventSelections = [this] {
            lanes->clearAllPlacedClipSelections();
            runtime->forEachInstrumentController([](TrackId, InstrumentTrackController& ctl) { ctl.clearClipSelection(); });
        };
        rows = std::make_unique<InstrumentTimelineRowCoordinator>(session, transport, *lanes, *inspector, viewport,
                                                                  *runtime, std::move(rc));
        rowsReady = true;
        lanes->setArrangementInteractionPeers(rows.get(), runtime.get());
        lanes->setActiveEditToolProvider([] { return EditTool::Pointer; });

        ArrangementMergeCoordinator::Callbacks mc;
        mc.isEditBlocked = [this] { return editBlocked; };
        mc.executeUndoableArrangementEdit = [this](const juce::String& label, std::function<bool()> mutator) {
            labels.push_back(label);
            undo->executeUndoableArrangementEdit(label, std::move(mutator));
        };
        mc.getMidiClipControllerForTrack = [this](const TrackId tid) { return runtime->getMidiClipControllerForTrack(tid); };
        mc.noteArrangementSelectionUndo = [this](ArrangementSelectionUndoSides s) {
            undo->noteArrangementSelectionForCurrentEdit(std::move(s));
        };
        mc.refreshAfterEdit = [this] { lanes->syncTracksFromSession(); };
        mc.showMessage = [this](const juce::String&, const juce::String& text) { messages.push_back(text); };
        merge = std::make_unique<ArrangementMergeCoordinator>(session, *lanes, std::move(mc));
        lanes->setOnArrangementEventContextMenuRequested([this] { ++menuRequests; });
        lanes->setSize(1600, 900);
    }

    ~Harness()
    {
        merge.reset();
        lanes.reset();
        rows.reset();
        runtime.reset();
    }

    void layout()
    {
        lanes->syncTracksFromSession();
        rows->syncInstrumentTimelineRowAttachmentToSession();
        lanes->resized();
    }

    [[nodiscard]] std::vector<ArrangementEventId> selection()
    {
        std::vector<ArrangementEventId> s;
        lanes->copyArrangementEventSelection(s);
        std::sort(s.begin(), s.end(), [](const ArrangementEventId& a, const ArrangementEventId& b) {
            return std::tie(a.trackId, a.eventId) < std::tie(b.trackId, b.eventId);
        });
        return s;
    }

    [[nodiscard]] const Track& track(const TrackId tid) const
    {
        const auto snap = session.loadSessionSnapshotForAudioThread();
        return snap->getTrack(snap->findTrackIndexById(tid));
    }

    [[nodiscard]] ClipWaveformView* audioLane(const TrackId tid) const
    {
        for (int i = 0; i < lanes->getNumChildComponents(); ++i)
        {
            if (auto* v = dynamic_cast<ClipWaveformView*>(lanes->getChildComponent(i)); v != nullptr && v->getTrackId() == tid)
            {
                return v;
            }
        }
        return nullptr;
    }

    [[nodiscard]] juce::Component* midiLaneAtY(const int rowIndexFromTop) const
    {
        std::vector<juce::Component*> out;
        for (int i = 0; i < lanes->getNumChildComponents(); ++i)
        {
            juce::Component* c = lanes->getChildComponent(i);
            if (c == nullptr || c->getWidth() < 80 || c->getX() < lanes->headerColumnWidthPx() - 2
                || dynamic_cast<ClipWaveformView*>(c) != nullptr || dynamic_cast<TrackHeaderView*>(c) != nullptr)
            {
                continue;
            }
            out.push_back(c);
        }
        std::sort(out.begin(), out.end(), [](auto* a, auto* b) { return a->getY() < b->getY(); });
        return rowIndexFromTop < (int)out.size() ? out[(size_t)rowIndexFromTop] : nullptr;
    }

    [[nodiscard]] float xOf(const std::int64_t sample) const
    {
        return (float)((double)(sample - viewport.getVisibleStartSamples()) / viewport.getSamplesPerPixel());
    }

    void rightClick(juce::Component& lane, const juce::Point<float> p)
    {
        juce::MouseInputSource src = juce::Desktop::getInstance().getMainMouseSource();
        const juce::Time now = juce::Time::getCurrentTime();
        lane.mouseDown(juce::MouseEvent(src, p, juce::ModifierKeys::rightButtonModifier, 0.f, 0.f, 0.f, 0.f, 0.f, &lane,
                                        &lane, now, p, now, 1, false));
        lane.mouseUp(juce::MouseEvent(src, p, juce::ModifierKeys(), 0.f, 0.f, 0.f, 0.f, 0.f, &lane, &lane, now, p, now,
                                      1, false));
    }
};

[[nodiscard]] PlacedClipId addAudio(Harness& h,
                                    const TrackId tid,
                                    const std::shared_ptr<const AudioClip>& m,
                                    const std::int64_t start,
                                    const std::int64_t trim,
                                    const std::int64_t len)
{
    expect(h.session.addPlacedClipFromExistingMaterial(m, start, trim, len, tid).wasOk(), "audio event placed");
    // Newest event is front-most: index 0.
    return h.track(tid).getPlacedClip(0).getId();
}

[[nodiscard]] const PlacedClip* findPlaced(const Track& t, const PlacedClipId id)
{
    for (const PlacedClip& p : t.getPlacedClips())
    {
        if (p.getId() == id)
        {
            return &p;
        }
    }
    return nullptr;
}

/// The production strip of one audio row (event gain/fades → pre-gain → fader → pan) over a range.
juce::AudioBuffer<float> renderStrip(Harness& h, const TrackId tid, const std::int64_t start, const int length)
{
    const auto snap = h.session.loadSessionSnapshotForAudioThread();
    juce::AudioBuffer<float> out(2, length);
    out.clear();
    playback_mix_helpers::renderAudioTrackPostStripToStereoScratch(*snap, start, length, 0, out.getWritePointer(0),
                                                                   out.getWritePointer(1), &h.plugins, kInvalidTrackId,
                                                                   start + length, snap->findTrackIndexById(tid));
    return out;
}

float maxAbsDiff(const juce::AudioBuffer<float>& a, const juce::AudioBuffer<float>& b)
{
    float m = 0.0f;
    for (int ch = 0; ch < juce::jmin(a.getNumChannels(), b.getNumChannels()); ++ch)
    {
        for (int i = 0; i < juce::jmin(a.getNumSamples(), b.getNumSamples()); ++i)
        {
            m = juce::jmax(m, std::abs(a.getSample(ch, i) - b.getSample(ch, i)));
        }
    }
    return m;
}

/// Independent reference of the clip-level rule (front-most event wins; trim; gain × linear fade).
float referenceSample(const std::vector<PlacedClip>& lane, const std::int64_t t, const int ch)
{
    for (const PlacedClip& p : lane) // index 0 = front-most
    {
        const std::int64_t rel = t - p.getStartSample();
        if (rel >= 0 && rel < p.getEffectiveLengthSamples())
        {
            const AudioClip& c = p.getAudioClip();
            const int srcCh = c.getNumChannels() == 1 ? 0 : ch;
            const float s = c.getAudio().getSample(srcCh, (int)(rel + p.getLeftTrimSamples()));
            const float g = event_amplitude::linearGain(p.getEventGainDb());
            if (p.getEventGainDb() == 0.0f && p.getFadeInSamples() <= 0 && p.getFadeOutSamples() <= 0)
            {
                return s;
            }
            if (event_amplitude::isConstantOverRun(rel, 1, p.getEffectiveLengthSamples(), p.getFadeInSamples(),
                                                   p.getFadeOutSamples()))
            {
                return s * g;
            }
            return s * (g * event_amplitude::envelopeAt(rel, p.getEffectiveLengthSamples(), p.getFadeInSamples(),
                                                        p.getFadeOutSamples()));
        }
    }
    return 0.0f;
}

int filesIn(const juce::File& dir)
{
    return dir.getNumberOfChildFiles(juce::File::findFiles, "*");
}

// -----------------------------------------------------------------------------
// Audio: gap, overlap, trim, gain, fades; parity; undo / redo; save / reload; sources unchanged
// -----------------------------------------------------------------------------
void testAudioMerge(Harness& h)
{
    const juce::File project = freshDir("audio-project");
    const juce::File audioDir = project.getChildFile("Audio");
    (void)audioDir.createDirectory();
    const auto stereo = writeSource(audioDir.getChildFile("source_stereo.wav"), 2, 60000, 0.013f);
    const auto mono = writeSource(audioDir.getChildFile("source_mono.wav"), 1, 30000, 0.021f);
    expect(stereo != nullptr && mono != nullptr, "source files decode");
    const juce::String stereoHash = sha256(audioDir.getChildFile("source_stereo.wav"));
    const juce::String monoHash = sha256(audioDir.getChildFile("source_mono.wav"));

    h.session.addTrack();
    const TrackId tid = h.session.getActiveTrackId();
    const PlacedClipId sharedOther = addAudio(h, tid, stereo, 200000, 0, 10000); // same material, outside
    const PlacedClipId c1 = addAudio(h, tid, stereo, 10000, 500, 20000);
    h.session.setClipEventAmplitude(c1, -6.0f, 3000, 4000);
    const PlacedClipId c2 = addAudio(h, tid, stereo, 25000, 100, 15000); // overlaps c1, front-most
    h.session.setClipEventAmplitude(c2, 3.0f, 2000, 0);
    const PlacedClipId c3 = addAudio(h, tid, mono, 50000, 700, 8000); // after a 10000-sample gap
    h.session.setClipEventAmplitude(c3, 0.0f, 0, 1000);
    const PlacedClipId touching = addAudio(h, tid, mono, 58000, 0, 4000); // touches the end: allowed
    expect(h.session.setTrackPreGainDb(tid, 2.5f), "pre-gain set (must not be baked)");
    h.session.setTrackChannelFaderGain(tid, 0.6f);
    expect(h.session.saveProjectToFile(h.transport, project.getChildFile("merge.dalproj"), kRate).wasOk(),
           "the project is saved (merge needs its Audio folder)");
    h.layout();

    const std::vector<PlacedClip> laneBefore = h.track(tid).getPlacedClips();
    const juce::AudioBuffer<float> stripBefore = renderStrip(h, tid, 5000, 70000);
    const PlacedClip otherBefore = *findPlaced(h.track(tid), sharedOther);

    // Selection, then a right-click on a selected event keeps all three.
    h.lanes->setArrangementEventSelection({ { ArrangementEventKind::AudioClip, tid, c1 },
                                            { ArrangementEventKind::AudioClip, tid, c2 },
                                            { ArrangementEventKind::AudioClip, tid, c3 } });
    expect(h.selection().size() == 3, "three audio events selected");
    ClipWaveformView* lane = h.audioLane(tid);
    expect(lane != nullptr && lane->getWidth() > 0, "the audio lane is laid out");
    if (lane != nullptr)
    {
        const int before = h.menuRequests;
        h.rightClick(*lane, { h.xOf(27000), lane->getHeight() * 0.7f });
        expect(h.menuRequests == before + 1, "right-click on an event asks for the event menu");
        expect(h.selection().size() == 3, "right-click on a selected event keeps the multi-selection");
    }
    const ArrangementMergeCoordinator::MenuState state = h.merge->mergeMenuState();
    expect(state.enabled && state.text == "Merge events", "Merge events is enabled for three events on one track");

    const int undoBefore = h.undo->undoStackSizeForDiagnostics();
    const int dirtyBefore = h.dirtyMarks;
    h.merge->mergeSelectedEvents();
    expect(h.merge->isMergeInProgress(), "the audio merge runs off the message thread");
    expect(h.undo->undoStackSizeForDiagnostics() == undoBefore, "nothing is recorded before the render is done");
    expect(h.merge->finishPendingMergeForTests(20000), "the audio merge finishes");
    expect(h.messages.empty(), "no error message");

    const Track& after = h.track(tid);
    const PlacedClip* merged = nullptr;
    for (const PlacedClip& p : after.getPlacedClips())
    {
        if (p.getId() != sharedOther && p.getId() != touching)
        {
            expect(merged == nullptr, "exactly one new event replaces the selection");
            merged = &p;
        }
    }
    expect(after.getNumPlacedClips() == 3, "merged + touching + shared-material event remain");
    expect(merged != nullptr, "the merged event exists");
    if (merged == nullptr)
    {
        return;
    }
    expect(merged->getStartSample() == 10000, "merged event starts at the earliest start");
    expect(merged->getEffectiveLengthSamples() == 48000, "merged event ends at the latest end (gap included)");
    expect(merged->getLeftTrimSamples() == 0 && merged->getMaterialLengthSamples() == 48000,
           "merged event plays the whole new file, and the file holds nothing beyond it");
    expect(merged->getEventGainDb() == 0.0f && merged->getFadeInSamples() == 0 && merged->getFadeOutSamples() == 0,
           "merged event has 0 dB and no fades");
    expect(merged->getAudioClip().getNumChannels() == 2, "stereo because a source is stereo");
    const juce::File mergedFile(merged->getAudioClip().getSourceFilePath());
    expect(mergedFile.getParentDirectory() == audioDir && mergedFile.getFileName().startsWith("merged_")
               && mergedFile.hasFileExtension("wav"),
           "the new file is a merged_*.wav in the project's Audio folder");
    {
        juce::WavAudioFormat wav;
        std::unique_ptr<juce::AudioFormatReader> r(wav.createReaderFor(new juce::FileInputStream(mergedFile), true));
        expect(r != nullptr && r->bitsPerSample == 32 && r->usesFloatingPointData && r->sampleRate == kRate,
               "the new file is a 32-bit float WAV at the project rate");
    }

    // The file holds exactly the clip-level rule (reference implementation), gap silent.
    float refDiff = 0.0f;
    bool gapSilent = true;
    for (std::int64_t t = 10000; t < 58000; ++t)
    {
        for (int ch = 0; ch < 2; ++ch)
        {
            const float got = merged->getAudioClip().getAudio().getSample(ch, (int)(t - 10000));
            refDiff = juce::jmax(refDiff, std::abs(got - referenceSample(laneBefore, t, ch)));
            if (t >= 40000 && t < 50000 && got != 0.0f)
            {
                gapSilent = false;
            }
        }
    }
    expect(refDiff == 0.0f, "merged samples equal the front-most / trim / gain / fade rule exactly");
    expect(gapSilent, "the gap between events is silence");

    // Through the unchanged track chain (pre-gain, fader, pan): the same sound.
    const juce::AudioBuffer<float> stripAfter = renderStrip(h, tid, 5000, 70000);
    expect(maxAbsDiff(stripBefore, stripAfter) < 2.0e-6f, "the track sounds the same before and after (strip parity)");

    expect(h.labels.back() == "Merge events" && h.undo->undoStackSizeForDiagnostics() == undoBefore + 1,
           "one undo step named Merge events");
    expect(h.dirtyMarks == dirtyBefore + 1, "the project is marked dirty once");
    expect(h.selection().size() == 1 && h.selection()[0].eventId == merged->getId(), "the merged event is selected");
    const PlacedClipId mergedId = merged->getId();
    const PlacedClip* other = findPlaced(after, sharedOther);
    expect(other != nullptr && other->getMaterial() == otherBefore.getMaterial()
               && other->getStartSample() == otherBefore.getStartSample()
               && other->getEffectiveLengthSamples() == otherBefore.getEffectiveLengthSamples(),
           "another event sharing the source material is untouched");

    // Undo: originals and their selection; Redo: the merge and its selection; the file stays.
    h.undo->invokeUndoFromWindowShortcut();
    {
        const Track& t = h.track(tid);
        const PlacedClip* r1 = findPlaced(t, c1);
        const PlacedClip* r2 = findPlaced(t, c2);
        const PlacedClip* r3 = findPlaced(t, c3);
        expect(r1 != nullptr && r2 != nullptr && r3 != nullptr && findPlaced(t, mergedId) == nullptr,
               "undo restores the original events");
        expect(r1 != nullptr && r1->getEventGainDb() == -6.0f && r1->getFadeInSamples() == 3000
                   && r1->getLeftTrimSamples() == 500,
               "undo restores full editability (trim, gain, fades)");
        expect(h.selection().size() == 3, "undo restores the original selection");
        expect(maxAbsDiff(stripBefore, renderStrip(h, tid, 5000, 70000)) == 0.0f, "undo sounds exactly like before");
        expect(mergedFile.existsAsFile(), "undo keeps the merged file (redo needs it)");
    }
    h.undo->invokeRedoFromWindowShortcut();
    expect(findPlaced(h.track(tid), mergedId) != nullptr && findPlaced(h.track(tid), c1) == nullptr,
           "redo restores the merge");
    expect(h.selection().size() == 1 && h.selection()[0].eventId == mergedId, "redo restores the merged selection");

    // Save + reload in a fresh session: the merged event reads its file back.
    const juce::File saved = project.getChildFile("merge-saved.dalproj");
    expect(h.session.saveProjectToFile(h.transport, saved, kRate).wasOk(), "save after merge");
    {
        Session reloaded;
        Transport t2;
        juce::StringArray skipped;
        juce::String note;
        expect(reloaded.loadProjectFromFile(t2, saved, kRate, skipped, note).wasOk() && skipped.isEmpty(),
               "the saved project reloads without missing files");
        const auto snap = reloaded.loadSessionSnapshotForAudioThread();
        bool found = false;
        for (int i = 0; i < snap->getNumTracks(); ++i)
        {
            for (const PlacedClip& p : snap->getTrack(i).getPlacedClips())
            {
                if (p.getStartSample() == 10000 && p.getEffectiveLengthSamples() == 48000)
                {
                    found = juce::File(p.getAudioClip().getSourceFilePath()) == mergedFile
                            && p.getEventGainDb() == 0.0f;
                    float d = 0.0f;
                    for (int ch = 0; ch < 2; ++ch)
                    {
                        for (int s = 0; s < 48000; ++s)
                        {
                            d = juce::jmax(d, std::abs(p.getAudioClip().getAudio().getSample(ch, s)
                                                       - merged->getAudioClip().getAudio().getSample(ch, s)));
                        }
                    }
                    expect(d == 0.0f, "reloaded merged audio is sample-identical");
                }
            }
        }
        expect(found, "reload: the merged event references the merged file");
    }
    expect(sha256(audioDir.getChildFile("source_stereo.wav")) == stereoHash
               && sha256(audioDir.getChildFile("source_mono.wav")) == monoHash,
           "the source files are never changed");
    expect(!audioDir.findChildFiles(juce::File::findFiles, false, "*.part").size(), "no temporary file is left");
}

// -----------------------------------------------------------------------------
// Refusals: an unselected event inside, other tracks, one event, unsaved project, file error
// -----------------------------------------------------------------------------
void testAudioRefusals(Harness& h)
{
    const juce::File project = freshDir("refusal-project");
    const juce::File audioDir = project.getChildFile("Audio");
    (void)audioDir.createDirectory();
    const auto m = writeSource(audioDir.getChildFile("r.wav"), 2, 40000, 0.01f);
    h.session.addTrack();
    const TrackId tid = h.session.getActiveTrackId();
    const PlacedClipId a = addAudio(h, tid, m, 0, 0, 10000);
    const PlacedClipId inside = addAudio(h, tid, m, 15000, 0, 5000);
    const PlacedClipId b = addAudio(h, tid, m, 30000, 0, 10000);
    h.session.addTrack();
    const TrackId other = h.session.getActiveTrackId();
    const PlacedClipId elsewhere = addAudio(h, other, m, 0, 0, 10000);
    const juce::Result savedResult = h.session.saveProjectToFile(h.transport, project.getChildFile("r.dalproj"), kRate);
    if (savedResult.failed())
    {
        std::printf("save: %s\n", savedResult.getErrorMessage().toRawUTF8());
    }
    expect(savedResult.wasOk(), "saved");
    h.layout();
    (void)inside;

    const auto snapBefore = h.session.loadSessionSnapshotForAudioThread();
    const int undoBefore = h.undo->undoStackSizeForDiagnostics();
    const int dirtyBefore = h.dirtyMarks;
    const int filesBefore = filesIn(audioDir);

    h.lanes->setArrangementEventSelection({ { ArrangementEventKind::AudioClip, tid, a },
                                            { ArrangementEventKind::AudioClip, tid, b } });
    auto state = h.merge->mergeMenuState();
    expect(!state.enabled && state.text == "Merge events (an unselected event lies in between)",
           "an unselected event inside the interval disables the command with the reason");
    h.messages.clear();
    h.merge->mergeSelectedEvents();
    expect(!h.messages.empty(), "invoking it anyway explains the refusal");
    expect(h.session.loadSessionSnapshotForAudioThread() == snapBefore && h.undo->undoStackSizeForDiagnostics() == undoBefore
               && h.dirtyMarks == dirtyBefore && h.selection().size() == 2 && filesIn(audioDir) == filesBefore,
           "a refused merge changes nothing (model, undo, dirty, selection, files)");

    h.lanes->setArrangementEventSelection({ { ArrangementEventKind::AudioClip, tid, a },
                                            { ArrangementEventKind::AudioClip, other, elsewhere } });
    state = h.merge->mergeMenuState();
    expect(!state.enabled && state.text == "Merge events (events on one track only)", "a cross-track selection is refused whole");
    h.lanes->setArrangementEventSelection({ { ArrangementEventKind::AudioClip, tid, a } });
    state = h.merge->mergeMenuState();
    expect(!state.enabled && state.text == "Merge events (select two or more events)", "one event is not enough");

    // a + inside: valid shape; unsaved project → the user is told before anything changes.
    h.lanes->setArrangementEventSelection({ { ArrangementEventKind::AudioClip, tid, a },
                                            { ArrangementEventKind::AudioClip, tid, inside } });
    const juce::File projectFile = h.session.getCurrentProjectFile();
    h.session.setCurrentProjectFile({});
    state = h.merge->mergeMenuState();
    expect(!state.enabled && state.text == "Merge events (save the project first)", "an unsaved project must be saved first");
    h.session.setCurrentProjectFile(projectFile);
    h.editBlocked = true;
    expect(!h.merge->mergeMenuState().enabled, "blocked while recording or loading");
    h.editBlocked = false;

    // Provoked file error: the project's "Audio" is a file, so the merged file cannot be written.
    const juce::File broken = freshDir("broken-project");
    (void)broken.getChildFile("Audio").replaceWithText("not a folder");
    h.session.setCurrentProjectFile(broken.getChildFile("broken.dalproj"));
    h.messages.clear();
    expect(h.merge->mergeMenuState().enabled, "the broken project still offers the command");
    h.merge->mergeSelectedEvents();
    expect(h.merge->finishPendingMergeForTests(20000), "the failing merge finishes");
    expect(!h.messages.empty() && h.messages.back().contains("Nothing was merged"), "the file error is reported");
    expect(h.session.loadSessionSnapshotForAudioThread() == snapBefore && h.undo->undoStackSizeForDiagnostics() == undoBefore
               && h.dirtyMarks == dirtyBefore && h.selection().size() == 2,
           "a file error leaves the model, undo, dirty and selection unchanged");
    expect(broken.getNumberOfChildFiles(juce::File::findFilesAndDirectories, "*") == 1
               && broken.getChildFile("Audio").existsAsFile(),
           "a failed merge leaves no partial files");
    h.session.setCurrentProjectFile(projectFile);

    // A stale result: the selection's events change while the worker renders.
    h.merge->mergeSelectedEvents();
    h.session.setClipEventAmplitude(a, -3.0f, 0, 0);
    const auto snapEdited = h.session.loadSessionSnapshotForAudioThread();
    expect(h.merge->finishPendingMergeForTests(20000), "the stale merge finishes");
    expect(h.session.loadSessionSnapshotForAudioThread() == snapEdited && h.undo->undoStackSizeForDiagnostics() == undoBefore,
           "a result for changed events is not published");
    expect(filesIn(audioDir) == filesBefore, "the stale result's file is removed");
}

// -----------------------------------------------------------------------------
// MIDI
// -----------------------------------------------------------------------------
InstrumentMidiClipId addMidi(InstrumentTrackController& ctl,
                             const std::int64_t start,
                             const std::int64_t anchor,
                             const std::int64_t length,
                             std::vector<TimelineMidiNote> notes,
                             std::vector<MidiCcPoint> cc = {},
                             std::vector<MidiPitchBendPoint> pb = {},
                             const int tpq = kDefaultExperimentalTicksPerQuarter)
{
    const InstrumentMidiClipId id = ctl.createEmptyTimelineMidiClipAtSamples(start);
    InstrumentMidiClip* c = ctl.getClipById(id);
    c->startSamples = start;
    c->timelineAnchorSamples = anchor;
    c->lengthSamples = length;
    c->pattern.bpm = 120.0; // 25 samples per tick at 960 PPQ and 48 kHz
    c->pattern.ticksPerQuarter = tpq;
    c->pattern.timelineNotes = std::move(notes);
    for (auto& n : c->pattern.timelineNotes)
    {
        ensureTimelineNoteUid(n);
    }
    c->pattern.ccPoints = std::move(cc);
    c->pattern.pitchBendPoints = std::move(pb);
    ctl.notifyClipPatternMutated(id);
    return id;
}

TimelineMidiNote note(const int pitch, const std::int64_t tick, const std::int64_t dur, const int ch = 1, const int vel = 100)
{
    TimelineMidiNote n;
    n.midiNote = pitch;
    n.startTick = tick;
    n.durationTicks = dur;
    n.channel = (std::uint8_t)ch;
    n.velocity = vel;
    n.offVelocity = 40;
    return n;
}

MidiCcPoint cc(const std::int64_t tick, const int controller, const int value, const bool linear = false)
{
    MidiCcPoint p;
    p.startTick = tick;
    p.controller = (std::uint8_t)controller;
    p.value = (std::uint8_t)value;
    p.channel = 1;
    p.interpolationToNext = linear ? MidiCcInterpolation::linear : MidiCcInterpolation::hold;
    return p;
}

void clearClips(InstrumentTrackController& ctl)
{
    std::vector<InstrumentMidiClipId> ids;
    for (const auto& c : ctl.getClips())
    {
        ids.push_back(c->id);
    }
    if (!ids.empty())
    {
        (void)ctl.removeInstrumentMidiClipsByIds(ids);
    }
}

[[nodiscard]] bool bakeSame(const std::shared_ptr<const InstrumentTrackRenderSnapshot>& a,
                            const std::shared_ptr<const InstrumentTrackRenderSnapshot>& b)
{
    juce::String why;
    return a != nullptr && b != nullptr && arrangement_merge::bakedEventsEquivalent(*a, *b, why);
}

void selectMidi(Harness& h, const TrackId tid, const std::vector<InstrumentMidiClipId>& ids)
{
    std::vector<ArrangementEventId> sel;
    for (const auto id : ids)
    {
        sel.push_back({ ArrangementEventKind::MidiClip, tid, id });
    }
    h.lanes->setArrangementEventSelection(sel);
}

void testMidiMerge(Harness& h)
{
    const auto tidOpt = h.session.appendExperimentalInstrumentShellTrack("Keys");
    const TrackId tid = tidOpt.value_or(kInvalidTrackId);
    InstrumentTrackController* ctl = h.runtime->getOrCreateInstrumentRuntimeForTrack(tid).second;
    expect(ctl != nullptr && ctl->bootstrapHalionSonicShellForSessionTrack(tid), "instrument row");
    if (ctl == nullptr)
    {
        return;
    }
    ctl->setTimelineSampleRate(kRate);
    h.layout();

    // X: anchored before its window (a hidden note before the start), a note crossing its end,
    //    sustain chased from before the window and still down at its end, a CC11 ramp.
    const InstrumentMidiClipId x = addMidi(*ctl, 48000, 24000, 60000,
                                           { note(60, 0, 200), note(62, 1000, 2000), note(64, 3000, 1000),
                                             note(67, 3000, 400, 2, 90) },
                                           { cc(900, 64, 127), cc(1200, 11, 20, true), cc(2400, 11, 100) });
    // Y: after a gap; two simultaneous notes; a note on X's pitch; its own CC11 and pitch bend.
    MidiPitchBendPoint bend;
    bend.startTick = 200;
    bend.value = 12000;
    const InstrumentMidiClipId y = addMidi(*ctl, 130000, 130000, 40000,
                                           { note(60, 0, 1200), note(64, 0, 1200), note(62, 40, 400) },
                                           { cc(0, 11, 64) }, { bend });
    // Z on top of Y (later in the stack): covers part of Y, so Y's note resumes after it.
    const InstrumentMidiClipId z = addMidi(*ctl, 140000, 140000, 6000, { note(72, 0, 100) });
    // W: unselected, touching the merged end — allowed and untouched.
    const InstrumentMidiClipId w = addMidi(*ctl, 170000, 170000, 10000, { note(50, 0, 100) });
    const auto bakeBefore = ctl->loadRenderSnapshotForAudioThread();
    const InstrumentMidiClip wBefore = *ctl->getClipById(w);
    const auto musicalBefore = ctl->buildExperimentalInstrumentMusicalUndoBlock();

    selectMidi(h, tid, { x, y, z });
    if (juce::Component* lane = h.midiLaneAtY(0))
    {
        const int before = h.menuRequests;
        h.rightClick(*lane, { h.xOf(60000), lane->getHeight() * 0.6f });
        expect(h.menuRequests == before + 1, "right-click on a MIDI event asks for the event menu");
        expect(h.selection().size() == 3, "right-click on a selected MIDI event keeps the selection");
    }
    expect(h.merge->mergeMenuState().enabled, "Merge events is enabled for three MIDI events");
    const int undoBefore = h.undo->undoStackSizeForDiagnostics();
    h.merge->mergeSelectedEvents();
    expect(h.messages.empty() || !h.messages.back().contains("MIDI"), "no MIDI refusal");
    expect(h.undo->undoStackSizeForDiagnostics() == undoBefore + 1 && h.labels.back() == "Merge events",
           "one undo step Merge events");
    expect(ctl->getClips().size() == 2, "the merged clip and the untouched W remain");
    const auto sel = h.selection();
    const InstrumentMidiClip* merged = sel.size() == 1 ? ctl->getClipById(sel[0].eventId) : nullptr;
    expect(merged != nullptr, "the merged clip is selected");
    if (merged == nullptr)
    {
        return;
    }
    expect(merged->startSamples == 48000 && merged->startSamples + merged->lengthSamples == 170000,
           "the merged window spans earliest start to latest end");
    expect(bakeSame(bakeBefore, ctl->loadRenderSnapshotForAudioThread()),
           "the merged track bakes the same notes, controllers and pitch bend (audible MIDI unchanged)");
    bool hidden = false;
    for (const auto& n : merged->pattern.timelineNotes)
    {
        hidden = hidden || absoluteSampleForTimelineNote(merged->timelineAnchorSamples, n, merged->pattern, kRate) < 48000;
    }
    expect(!hidden, "a note hidden before a window does not become audible");
    int simultaneous = 0;
    for (const auto& n : merged->pattern.timelineNotes)
    {
        if (absoluteSampleForTimelineNote(merged->timelineAnchorSamples, n, merged->pattern, kRate) == 130000)
        {
            ++simultaneous;
        }
    }
    expect(simultaneous == 2, "simultaneous notes from one event both stay");
    const InstrumentMidiClip* wAfter = ctl->getClipById(w);
    expect(wAfter != nullptr && wAfter->startSamples == wBefore.startSamples
               && wAfter->pattern.timelineNotes.size() == wBefore.pattern.timelineNotes.size(),
           "a touching unselected clip is untouched");

    // Independence: editing the merged clip does not change any other clip.
    {
        InstrumentMidiClip* m = ctl->getClipById(merged->id);
        m->pattern.timelineNotes.front().velocity = 11;
        ctl->notifyClipPatternMutated(m->id);
        expect(ctl->getClipById(w)->pattern.timelineNotes.front().velocity == wBefore.pattern.timelineNotes.front().velocity,
               "the merged clip owns its pattern");
        m->pattern.timelineNotes.front().velocity = 100;
        ctl->notifyClipPatternMutated(m->id);
    }

    // Save + read back: the merged clip round-trips through the project file.
    const juce::File projectDir = freshDir("midi-project");
    const juce::File projectFile = projectDir.getChildFile("midi.dalproj");
    const auto musicalAfter = ctl->buildExperimentalInstrumentMusicalUndoBlock();
    const juce::Result midiSaved = h.session.saveProjectToFile(
        h.transport, projectFile, kRate, nullptr,
        [&](const TrackId t) { return h.runtime->getMidiClipControllerForTrack(t); });
    if (midiSaved.failed())
    {
        std::printf("save: %s\n", midiSaved.getErrorMessage().toRawUTF8());
    }
    expect(midiSaved.wasOk(), "MIDI project saved");
    ProjectFileV1 read;
    expect(readProjectFile(projectFile, read).wasOk(), "MIDI project read back");
    std::vector<ProjectFileExperimentalInstrumentTrackV1> rows;
    for (auto t : read.experimentalInstrumentTracks)
    {
        if (t.trackId == tid)
        {
            stripExperimentalInstrumentTrackPluginFieldsForUndo(t);
            rows.push_back(t);
        }
    }
    std::vector<ProjectFileExperimentalInstrumentTrackV1> live { musicalAfter };
    stripExperimentalInstrumentTrackPluginFieldsForUndo(live.front());
    expect(rows.size() == 1 && experimentalInstrumentTracksMusicalUndoEqual(rows, live),
           "the saved file holds the merged clip exactly");

    // Undo / redo.
    const auto bakeMerged = ctl->loadRenderSnapshotForAudioThread();
    h.undo->invokeUndoFromWindowShortcut();
    {
        std::vector<ProjectFileExperimentalInstrumentTrackV1> a { musicalBefore };
        std::vector<ProjectFileExperimentalInstrumentTrackV1> b { ctl->buildExperimentalInstrumentMusicalUndoBlock() };
        expect(experimentalInstrumentTracksMusicalUndoEqual(a, b), "undo restores the original clips exactly");
        expect(h.selection().size() == 3, "undo restores the original MIDI selection");
        expect(bakeSame(bakeBefore, ctl->loadRenderSnapshotForAudioThread()), "undo plays as before");
    }
    h.undo->invokeRedoFromWindowShortcut();
    expect(ctl->getClips().size() == 2 && h.selection().size() == 1 && bakeSame(bakeMerged, ctl->loadRenderSnapshotForAudioThread()),
           "redo restores the merged clip and its selection");

    // ---- Scissors parts (divided content) + a legacy split pair (both copies hold every note) ----
    clearClips(*ctl);
    const InstrumentMidiClipId whole = addMidi(*ctl, 0, 0, 96000,
                                               { note(60, 0, 1000), note(62, 1500, 1000), note(64, 2500, 600),
                                                 note(64, 3300, 200) },
                                               { cc(0, 64, 127), cc(1600, 64, 0), cc(2000, 1, 30, true), cc(3000, 1, 90) });
    expect(ctl->splitInstrumentMidiClip(whole, 48000), "scissors split");
    std::vector<InstrumentMidiClipId> parts;
    for (const auto& c : ctl->getClips())
    {
        parts.push_back(c->id);
    }
    // Legacy pair: two windows over one full copy each (the pre-b466b2c split shape).
    const InstrumentMidiClipId legacyL = addMidi(*ctl, 200000, 200000, 30000,
                                                 { note(60, 0, 1500), note(62, 1500, 300) }, { cc(0, 64, 127) });
    const InstrumentMidiClipId legacyR = addMidi(*ctl, 230000, 200000, 30000,
                                                 { note(60, 0, 1500), note(62, 1500, 300) }, { cc(0, 64, 127) });
    const auto bakeSplit = ctl->loadRenderSnapshotForAudioThread();
    const std::size_t segmentsBefore = bakeSplit->notes.size();

    selectMidi(h, tid, parts);
    h.merge->mergeSelectedEvents();
    expect(bakeSame(bakeSplit, ctl->loadRenderSnapshotForAudioThread()), "scissors parts merge back with the same sound");
    selectMidi(h, tid, { legacyL, legacyR });
    h.merge->mergeSelectedEvents();
    expect(bakeSame(bakeSplit, ctl->loadRenderSnapshotForAudioThread()), "a legacy split pair merges with the same sound");
    expect(ctl->loadRenderSnapshotForAudioThread()->notes.size() == segmentsBefore,
           "shared source notes are not duplicated");
    std::size_t storedNotes = 0;
    for (const auto& c : ctl->getClips())
    {
        storedNotes += c->pattern.timelineNotes.size();
    }
    expect(storedNotes == segmentsBefore, "each audible note is stored once (no hidden copies carried over)");

    // ---- Refusals that keep the sound: off-grid boundary, different PPQ ----
    clearClips(*ctl);
    const InstrumentMidiClipId p = addMidi(*ctl, 0, 0, 24013, { note(60, 0, 2000) }); // note cut at 24013
    const InstrumentMidiClipId q = addMidi(*ctl, 30000, 30000, 10000, { note(62, 0, 100) });
    const auto bakeOff = ctl->loadRenderSnapshotForAudioThread();
    const int undoOff = h.undo->undoStackSizeForDiagnostics();
    selectMidi(h, tid, { p, q });
    h.messages.clear();
    h.merge->mergeSelectedEvents();
    // A window end between the source ticks (a note cut at sample 24013) used to be refused; the
    // merged clip now takes a finer PPQ and keeps that note-off sample exactly.
    expect(h.messages.empty() && h.undo->undoStackSizeForDiagnostics() == undoOff + 1 && ctl->getClips().size() == 1
               && bakeSame(bakeOff, ctl->loadRenderSnapshotForAudioThread()),
           "a cut between the source ticks merges and keeps every MIDI event at the same sample");
    clearClips(*ctl);
    const InstrumentMidiClipId r1 = addMidi(*ctl, 0, 0, 24000, { note(60, 0, 100) });
    const InstrumentMidiClipId r2 = addMidi(*ctl, 24000, 24000, 24000, { note(60, 0, 100) }, {}, {}, 480);
    const auto bakePpq = ctl->loadRenderSnapshotForAudioThread();
    selectMidi(h, tid, { r1, r2 });
    h.messages.clear();
    h.merge->mergeSelectedEvents();
    expect(h.messages.empty() && ctl->getClips().size() == 1 && bakeSame(bakePpq, ctl->loadRenderSnapshotForAudioThread()),
           "events with different PPQ merge (the merged clip is rebuilt from the baked samples)");

    // ---- Sustain held into a cover that never releases it: not representable → refused ----
    clearClips(*ctl);
    const InstrumentMidiClipId held = addMidi(*ctl, 0, 0, 48000, { note(60, 0, 500) }, { cc(0, 64, 127) });
    const InstrumentMidiClipId cover = addMidi(*ctl, 24000, 24000, 48000, { note(62, 0, 100) });
    selectMidi(h, tid, { held, cover });
    h.messages.clear();
    const int undoHeld = h.undo->undoStackSizeForDiagnostics();
    h.merge->mergeSelectedEvents();
    expect(!h.messages.empty() && h.undo->undoStackSizeForDiagnostics() == undoHeld,
           "a pedal that the original never releases is refused, not silently changed");
}

void testMidiTrackMerge(Harness& h)
{
    const auto tidOpt = h.session.addMidiTrack();
    const TrackId tid = tidOpt.value_or(kInvalidTrackId);
    InstrumentTrackController* ctl = h.runtime->getOrCreateMidiContentControllerForTrack(tid);
    expect(ctl != nullptr && ctl->bootstrapMidiContentShellForSessionTrack(tid), "MIDI track content shell");
    if (ctl == nullptr)
    {
        return;
    }
    ctl->setTimelineSampleRate(kRate);
    h.layout();
    const InstrumentMidiClipId a = addMidi(*ctl, 0, 0, 24000, { note(48, 0, 400, 3) }, { cc(0, 7, 90) });
    const InstrumentMidiClipId b = addMidi(*ctl, 48000, 48000, 24000, { note(50, 0, 400, 3) });
    const auto before = ctl->loadRenderSnapshotForAudioThread();
    selectMidi(h, tid, { a, b });
    h.merge->mergeSelectedEvents();
    expect(ctl->getClips().size() == 1 && bakeSame(before, ctl->loadRenderSnapshotForAudioThread()),
           "two events on a MIDI track merge with the same MIDI (channel kept)");
}
} // namespace

namespace
{
/// `--make-fixture <dir>`: a small saved project for a manual / desktop check of the command in
/// the app (audio row: three events with a gap, an overlap, trims, gain and fades; MIDI row: two
/// clips with a gap). Never a user project.
int makeFixture(const juce::File& dir)
{
    (void)dir.deleteRecursively();
    (void)dir.getChildFile("Audio").createDirectory();
    Harness h;
    const auto stereo = writeSource(dir.getChildFile("Audio").getChildFile("fixture_stereo.wav"), 2, 4 * 48000, 0.013f);
    h.session.addTrack();
    const TrackId audio = h.session.getActiveTrackId();
    const PlacedClipId a = addAudio(h, audio, stereo, 48000, 2000, 60000);
    h.session.setClipEventAmplitude(a, -4.0f, 6000, 9000);
    const PlacedClipId b = addAudio(h, audio, stereo, 96000, 30000, 48000);
    h.session.setClipEventAmplitude(b, 2.0f, 3000, 0);
    (void)addAudio(h, audio, stereo, 180000, 60000, 40000);
    const TrackId midi = h.session.addMidiTrack().value_or(kInvalidTrackId);
    InstrumentTrackController* ctl = h.runtime->getOrCreateMidiContentControllerForTrack(midi);
    if (ctl == nullptr || !ctl->bootstrapMidiContentShellForSessionTrack(midi))
    {
        return 2;
    }
    ctl->setTimelineSampleRate(kRate);
    (void)addMidi(*ctl, 48000, 48000, 48000, { note(60, 0, 960), note(64, 960, 480) }, { cc(0, 64, 127) });
    (void)addMidi(*ctl, 144000, 144000, 48000, { note(67, 0, 960), note(72, 480, 960) });
    const juce::Result r = h.session.saveProjectToFile(
        h.transport, dir.getChildFile("merge-fixture.dalproj"), kRate, nullptr,
        [&](const TrackId t) { return h.runtime->getMidiClipControllerForTrack(t); });
    std::printf("fixture: %s %s\n", dir.getChildFile("merge-fixture.dalproj").getFullPathName().toRawUTF8(),
                r.wasOk() ? "ok" : r.getErrorMessage().toRawUTF8());
    return r.wasOk() ? 0 : 1;
}
} // namespace

bool isStabilityTestModeActive() noexcept
{
    return false;
}


// -----------------------------------------------------------------------------
// Scissors -> move apart -> Merge events (the reported refusal): the moved half's anchor is off
// the source tick grid. Compared against an independent sample-domain reference.
// -----------------------------------------------------------------------------
struct Seg
{
    std::int64_t on = 0;
    std::int64_t off = 0;
    int note = 0;
    int ch = 0;
    int vel = 0;
    friend bool operator<(const Seg& a, const Seg& b)
    {
        return std::tie(a.on, a.off, a.note, a.ch, a.vel) < std::tie(b.on, b.off, b.note, b.ch, b.vel);
    }
    friend bool operator==(const Seg& a, const Seg& b) { return !(a < b) && !(b < a); }
};

std::vector<Seg> segsOf(const InstrumentTrackRenderSnapshot& s)
{
    std::vector<Seg> v;
    for (const auto& n : s.notes)
    {
        v.push_back({ n.absSample, n.noteOffAbsSample, n.midiNote, n.midiChannel, n.velocity });
    }
    std::sort(v.begin(), v.end());
    return v;
}

/// Independent reference of the scissors + move rule in samples (no tick conversion): a segment
/// whose note-on lies before the cut stays and ends at the cut at the latest; one at or after the
/// cut moves by `delta` with the right half's window.
std::vector<Seg> splitMoveReference(const std::vector<Seg>& in, const std::int64_t cut, const std::int64_t delta)
{
    std::vector<Seg> out;
    for (Seg s : in)
    {
        if (s.on < cut)
        {
            s.off = juce::jmin(s.off, cut);
        }
        else
        {
            s.on += delta;
            s.off += delta;
        }
        out.push_back(s);
    }
    std::sort(out.begin(), out.end());
    return out;
}

/// Note-on samples of a 960-or-other-PPQ pattern from first principles (long double, not the
/// engine's helper): anchor + round(tick * 60 * sr / (bpm * ppq)).
std::int64_t referenceOnSample(const std::int64_t anchor, const std::int64_t tick, const double bpm, const int ppq, const double sr)
{
    const long double s = (long double)tick * 60.0L * (long double)sr / ((long double)bpm * (long double)ppq);
    return anchor + (std::int64_t)std::llround((double)s);
}

void splitMoveMergeScenario(Harness& h, const TrackId tid, InstrumentTrackController& ctl, const double sr, const double bpm,
                            const bool snapOn, const int ppq, const char* label)
{
    clearClips(ctl);
    ctl.setTimelineSampleRate(sr);
    h.session.setProjectBpm(bpm);
    SnapSettings snap;
    snap.enabled = snapOn;
    snap.resolution = SnapResolution::Straight_1_16;
    h.session.setArrangementSnapSettings(snap);
    const auto snapped = [&](const std::int64_t s) {
        return snapSampleToGridIfEnabled(s, h.session.getArrangementSnapSettings(), h.session.getProjectMusicalTime(), sr);
    };
    const int q = ppq; // ticks per quarter of the source clip
    const std::int64_t start = (std::int64_t)std::llround(64.0 * sr); // about 64 s into the project
    const std::int64_t length = (std::int64_t)std::llround(4.0 * 4.0 * 60.0 / bpm * sr); // 4 bars of 4/4
    // A drum pattern: eighths on 36 / 38 / 42 across all channels used, varied velocities, one long
    // note across the cut, sustain down before the cut and up after it, a CC7 ramp, pitch bend.
    std::vector<TimelineMidiNote> notes;
    for (int i = 0; i < 28; ++i)
    {
        notes.push_back(note(i % 3 == 0 ? 36 : (i % 3 == 1 ? 38 : 42), (std::int64_t)i * q / 2, q / 4, i % 2 == 0 ? 10 : 1, 60 + i));
    }
    notes.push_back(note(49, (std::int64_t)q * 5 + q / 3, q * 3)); // crosses the cut
    const InstrumentMidiClipId whole = addMidi(ctl, start, start, length, notes,
                                               { cc((std::int64_t)q * 5, 64, 127), cc((std::int64_t)q * 9, 64, 0),
                                                 cc(0, 7, 40, true), cc((std::int64_t)q * 12, 7, 110) },
                                               {}, ppq);
    if (InstrumentMidiClip* c = ctl.getClipById(whole))
    {
        c->pattern.bpm = bpm;
        MidiPitchBendPoint pb;
        pb.startTick = (std::int64_t)q * 7;
        pb.value = 11000;
        c->pattern.pitchBendPoints = { pb };
        ctl.notifyClipPatternMutated(whole);
    }
    const auto bakeWhole = ctl.loadRenderSnapshotForAudioThread();
    // The source bake matches the first-principles positions (guards the reference itself).
    bool refOk = true;
    for (const auto& n : ctl.getClipById(whole)->pattern.timelineNotes)
    {
        // Exact rational position tick * 60 * sr / (bpm * ppq) (integer tempo and rate here): the
        // nearest sample, or either neighbour when it lies exactly half-way (the engine's double
        // arithmetic may resolve an exact tie either way).
        const std::int64_t num = n.startTick * 60 * (std::int64_t)sr;
        const std::int64_t den = (std::int64_t)bpm * q;
        const std::int64_t floorS = num / den;
        const std::int64_t rem2 = 2 * (num % den);
        bool found = false;
        for (const auto& s : bakeWhole->notes)
        {
            const std::int64_t rel = s.absSample - start;
            const bool exact = rem2 < den ? rel == floorS : (rem2 > den ? rel == floorS + 1 : (rel == floorS || rel == floorS + 1));
            found = found || (exact && s.midiNote == n.midiNote);
        }
        if (!found && refOk)
        {
            std::int64_t nearest = -1;
            for (const auto& s : bakeWhole->notes)
            {
                if (s.midiNote == n.midiNote && (nearest < 0 || std::llabs(s.absSample - start - floorS) < std::llabs(nearest - floorS)))
                {
                    nearest = s.absSample - start;
                }
            }
            std::printf("       diag %s: tick %lld exact %lld + %lld/%lld, engine %lld\n", label, (long long)n.startTick,
                        (long long)floorS, (long long)(num % den), (long long)den, (long long)nearest);
        }
        refOk = refOk && found;
    }
    expect(refOk, (juce::String(label) + ": source notes sit where the independent formula puts them").toRawUTF8());

    // Scissors (production split, one undo step as the lane's scissors do).
    const std::int64_t cut = snapped(start + (std::int64_t)std::llround(6.0 * 60.0 / bpm * sr) + 1371);
    h.undo->executeUndoableInstrumentEdit("Split MIDI clip", [&] { return ctl.splitInstrumentMidiClip(whole, cut); });
    InstrumentMidiClipId rightId = 0;
    for (const auto& c : ctl.getClips())
    {
        rightId = c->id != whole ? c->id : rightId;
    }
    expect(ctl.getClips().size() == 2 && rightId != 0, (juce::String(label) + ": scissors split the event").toRawUTF8());
    // Move the right half apart (production move, one undo step; snapped like a lane drag).
    const std::int64_t rightStart = ctl.getClipById(rightId)->startSamples;
    const std::int64_t delta = snapped(rightStart + (std::int64_t)std::llround(1.3 * 4.0 * 60.0 / bpm * sr) + 12347) - rightStart;
    h.undo->executeUndoableInstrumentEdit("Move MIDI clip", [&] { return ctl.shiftInstrumentMidiClipsByDelta({ rightId }, delta); });
    const auto bakeApart = ctl.loadRenderSnapshotForAudioThread();
    const std::vector<Seg> expected = splitMoveReference(segsOf(*bakeWhole), cut, delta);
    expect(segsOf(*bakeApart) == expected, (juce::String(label) + ": split + move plays as the sample reference says").toRawUTF8());
    const InstrumentMidiClip* left = ctl.getClipById(whole);
    const InstrumentMidiClip* right = ctl.getClipById(rightId);
    const std::int64_t leftEnd = left->startSamples + left->lengthSamples;
    const std::int64_t gapStart = leftEnd;
    const std::int64_t gapEnd = right->startSamples;

    // Merge events (the user's gesture).
    selectMidi(h, tid, { whole, rightId });
    h.messages.clear();
    const int undoBefore = h.undo->undoStackSizeForDiagnostics();
    h.merge->mergeSelectedEvents();
    expect(h.messages.empty(), (juce::String(label) + ": Merge events is not refused" + (h.messages.empty() ? juce::String() : ": " + h.messages.back())).toRawUTF8());
    expect(ctl.getClips().size() == 1 && h.undo->undoStackSizeForDiagnostics() == undoBefore + 1,
           (juce::String(label) + ": one merged event, one undo step").toRawUTF8());
    const auto bakeMerged = ctl.loadRenderSnapshotForAudioThread();
    expect(segsOf(*bakeMerged) == expected, (juce::String(label) + ": every note-on / note-off at the same sample (independent reference)").toRawUTF8());
    expect(bakeSame(bakeApart, bakeMerged), (juce::String(label) + ": CC, sustain, chase and pitch bend send the same values at the same samples").toRawUTF8());
    bool silentGap = true;
    for (const auto& s : bakeMerged->notes)
    {
        silentGap = silentGap && !(s.absSample >= gapStart && s.absSample < gapEnd);
    }
    expect(silentGap, (juce::String(label) + ": the gap stays empty").toRawUTF8());
    const InstrumentMidiClip* merged = ctl.getClips().front().get();
    expect(merged->startSamples == left->startSamples || merged->startSamples == start,
           (juce::String(label) + ": the merged event starts where the left half started").toRawUTF8());
    expect(merged->pattern.timelineNotes.size() == expected.size(),
           (juce::String(label) + ": each audible note stored once (no copies from the split halves)").toRawUTF8());
    if (merged->pattern.ticksPerQuarter > 32767)
    {
        // MIDI export: a Standard MIDI File holds at most 32767 ticks per quarter; the merged clip
        // is written at 30720 PPQ, every note within half a file tick of its exact time.
        juce::MidiFile file;
        const InstrumentMidiClipExportResult ex = buildInstrumentMidiClipMidiFile(*merged, kTrackMidiOutputChannelAny, sr, file);
        bool withinHalfTick = ex.ok && file.getTimeFormat() == 30720;
        if (withinHalfTick && file.getNumTracks() >= 2)
        {
            const juce::MidiMessageSequence* seq = file.getTrack(1);
            int ons = 0;
            for (int i = 0; i < seq->getNumEvents(); ++i)
            {
                const juce::MidiMessage& m = seq->getEventPointer(i)->message;
                if (!m.isNoteOn())
                {
                    continue;
                }
                ++ons;
                const double mergedTicks = m.getTimeStamp() * (double)merged->pattern.ticksPerQuarter / 30720.0;
                const double halfFileTick = 0.5 * (double)merged->pattern.ticksPerQuarter / 30720.0 + 1e-9;
                bool near = false;
                for (const auto& n : merged->pattern.timelineNotes)
                {
                    near = near || (n.midiNote == m.getNoteNumber() && std::abs((double)n.startTick - mergedTicks) <= halfFileTick);
                }
                withinHalfTick = withinHalfTick && near;
            }
            withinHalfTick = withinHalfTick && ons > 0;
        }
        expect(withinHalfTick,
               (juce::String(label) + ": MIDI export above the SMF limit writes 30720 PPQ within half a file tick").toRawUTF8());
    }
    std::printf("       %s: merged PPQ %d (source %d), cut %lld, move %lld samples\n", label,
                merged->pattern.ticksPerQuarter, ppq, (long long)(cut - start), (long long)delta);

    // Undo / redo: the halves and their selection come back; redo the merge.
    h.undo->invokeUndoFromWindowShortcut();
    expect(ctl.getClips().size() == 2 && ctl.getClipById(whole) != nullptr && ctl.getClipById(rightId) != nullptr
               && segsOf(*ctl.loadRenderSnapshotForAudioThread()) == expected && h.selection().size() == 2,
           (juce::String(label) + ": undo restores both halves and their selection").toRawUTF8());
    h.undo->invokeRedoFromWindowShortcut();
    expect(ctl.getClips().size() == 1 && segsOf(*ctl.loadRenderSnapshotForAudioThread()) == expected,
           (juce::String(label) + ": redo restores the merged event").toRawUTF8());

    // Save / reopen: the stored ticks + PPQ give back the same samples (independent formula).
    {
        const juce::File file = freshDir("split-move-merge").getChildFile("split-move-merge.dalproj");
        const bool saved = h.session.saveProjectToFile(h.transport, file, sr, nullptr,
                                                       [&](const TrackId t) { return h.runtime->getMidiClipControllerForTrack(t); })
                               .wasOk();
        ProjectFileV1 read;
        bool sameOnSamples = saved && readProjectFile(file, read).wasOk();
        if (sameOnSamples)
        {
            std::vector<std::int64_t> fileOns;
            for (const auto& row : read.experimentalInstrumentTracks)
            {
                if (row.trackId != tid)
                {
                    continue;
                }
                for (const auto& c : row.clips)
                {
                    const std::int64_t anchor = c.timelineAnchorSamples.value_or(c.startSamples);
                    for (const auto& n : c.timelineNotes)
                    {
                        fileOns.push_back(referenceOnSample(anchor, n.startTick, c.bpm, c.ticksPerQuarter, sr));
                    }
                }
            }
            std::vector<std::int64_t> expectedOns;
            for (const auto& s : expected)
            {
                expectedOns.push_back(s.on);
            }
            std::sort(fileOns.begin(), fileOns.end());
            sameOnSamples = fileOns == expectedOns;
        }
        expect(sameOnSamples, (juce::String(label) + ": save / reopen keeps every note-on sample").toRawUTF8());
    }

    // Repeat: split the merged event again off-grid, move apart again, merge again: no drift.
    // (Undo / redo re-created the clips: read the merged id again, never through an old pointer.)
    const InstrumentMidiClipId mergedId = ctl.getClips().front()->id;
    const auto bakeBefore2 = ctl.loadRenderSnapshotForAudioThread();
    const std::int64_t cut2 = snapped(start + (std::int64_t)std::llround(9.0 * 60.0 / bpm * sr) + 777);
    h.undo->executeUndoableInstrumentEdit("Split MIDI clip", [&] { return ctl.splitInstrumentMidiClip(mergedId, cut2); });
    InstrumentMidiClipId right2 = 0;
    for (const auto& c : ctl.getClips())
    {
        right2 = c->id != mergedId ? c->id : right2;
    }
    const std::int64_t r2Start = ctl.getClipById(right2)->startSamples;
    const std::int64_t delta2 = snapped(r2Start + (std::int64_t)std::llround(0.7 * 4.0 * 60.0 / bpm * sr) + 4321) - r2Start;
    h.undo->executeUndoableInstrumentEdit("Move MIDI clip", [&] { return ctl.shiftInstrumentMidiClipsByDelta({ right2 }, delta2); });
    const std::vector<Seg> expected2 = splitMoveReference(segsOf(*bakeBefore2), cut2, delta2);
    selectMidi(h, tid, { mergedId, right2 });
    h.messages.clear();
    h.merge->mergeSelectedEvents();
    const auto after2 = segsOf(*ctl.loadRenderSnapshotForAudioThread());
    if (!(h.messages.empty() && ctl.getClips().size() == 1 && after2 == expected2))
    {
        std::printf("       diag %s: msg='%s' clips=%d segs=%d expected=%d\n", label,
                    h.messages.empty() ? "" : h.messages.back().toRawUTF8(), (int)ctl.getClips().size(), (int)after2.size(),
                    (int)expected2.size());
        for (size_t i = 0; i < juce::jmin(after2.size(), expected2.size()); ++i)
        {
            if (!(after2[i] == expected2[i]))
            {
                std::printf("       diag first diff: got on %lld off %lld n%d, want on %lld off %lld n%d\n", (long long)after2[i].on,
                            (long long)after2[i].off, after2[i].note, (long long)expected2[i].on, (long long)expected2[i].off,
                            expected2[i].note);
                break;
            }
        }
    }
    expect(h.messages.empty() && ctl.getClips().size() == 1 && after2 == expected2,
           (juce::String(label) + ": a second split / move / merge stays exact (no drift)").toRawUTF8());
}

void testSplitMoveMerge()
{
    struct Case
    {
        double sr;
        double bpm;
        bool snap;
        int ppq;
        const char* label;
    };
    const Case cases[] = {
        { 48000.0, 120.0, false, 960, "48k 120 BPM snap off" },
        { 48000.0, 120.0, true, 960, "48k 120 BPM snap on" },
        { 44100.0, 120.0, true, 960, "44.1k 120 BPM snap on" },
        { 44100.0, 133.0, false, 960, "44.1k 133 BPM snap off" },
        { 48000.0, 97.0, true, 960, "48k 97 BPM snap on" },
        { 44100.0, 76.0, false, 480, "44.1k 76 BPM snap off, 480 PPQ source (merged PPQ above the SMF limit)" },
        { 48000.0, 60.0, false, 960, "48k 60 BPM snap off" },
    };
    for (const Case& c : cases)
    {
        // A fresh session per case: the session's timeline reference rate is fixed by its first
        // save (TLD-1), so each sample rate needs its own session, as each project has its own.
        Harness h;
        const TrackId tid = h.session.appendExperimentalInstrumentShellTrack("Drums").value_or(kInvalidTrackId);
        InstrumentTrackController* ctl = h.runtime->getOrCreateInstrumentRuntimeForTrack(tid).second;
        expect(ctl != nullptr && ctl->bootstrapGrooveAgentShellForSessionTrack(tid), "drum row");
        if (ctl == nullptr)
        {
            continue;
        }
        h.layout();
        splitMoveMergeScenario(h, tid, *ctl, c.sr, c.bpm, c.snap, c.ppq, c.label);
    }
}

int main(int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI gui;
    if (argc >= 3 && juce::String(argv[1]) == "--make-fixture")
    {
        return makeFixture(juce::File(juce::String(argv[2])));
    }
    // One session per scenario: a save is refused when the session holds audio from another
    // project's Audio folder, exactly as in the app.
    {
        Harness h;
        testAudioMerge(h);
    }
    {
        Harness h;
        testAudioRefusals(h);
    }
    {
        Harness h;
        testMidiMerge(h);
        testMidiTrackMerge(h);
    }
    testSplitMoveMerge();
    std::printf("%d checks, %d failure(s)\n", checks, failures);
    return failures == 0 ? 0 : 1;
}

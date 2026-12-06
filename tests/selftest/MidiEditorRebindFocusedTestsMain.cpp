// =============================================================================
// MidiEditorRebindFocusedTests — the MIDI editor after arrangement Copy / Paste, kept open
// =============================================================================
//
// Production pieces only: Session, TrackLanesView, InstrumentTimelineRowCoordinator (lane mouse
// handlers, double-click open), InstrumentRuntimeCoordinator (Groove Agent shells with a
// deterministic test instrument in each host), ClipPasteboardController (Ctrl+C / Ctrl+V),
// UndoRedoCoordinator and MidiEditorPresenter + ExperimentalMidiEditorWindow wired exactly like
// `MainAppWindow`. The test instrument and a MIDI capture sink on each host show where audition
// goes; it is not Groove Agent.
// =============================================================================

#include "app/ClipPasteboardController.h"
#include "app/InstrumentMusicalUndoSnapshot.h"
#include "app/InstrumentRuntimeCoordinator.h"
#include "app/InstrumentTimelineRowCoordinator.h"
#include "app/ArrangementMergeCoordinator.h"
#include "app/InsertSilenceCommand.h"
#include "app/WindowPlacementGroupsCoordinator.h"
#include "io/ProjectFile.h"
#include "ui/UiLayoutSettingsStore.h"
#include "ui/WindowOwnership.h"
#include "app/MidiEditorPresenter.h"
#include "app/UndoRedoCoordinator.h"
#include "audio/LatencySettingsStore.h"
#include "diagnostics/StabilityScenarioRunner.h"
#include "domain/Session.h"
#include "engine/PlaybackEngine.h"
#include "engine/RecorderService.h"
#include "instruments/InstrumentTrackController.h"
#include "io/AudioWaveformCache.h"
#include "plugins/ExperimentalInstrumentHost.h"
#include "plugins/PluginInsertHost.h"
#include "transport/Transport.h"
#include "ui/ClipWaveformView.h"
#include "ui/InspectorView.h"
#include "ui/TimelineViewportModel.h"
#include "ui/TrackHeaderView.h"
#include "ui/TrackLanesView.h"
#include "ui/experimental/ExperimentalMidiEditorWindow.h"
#include "ui/experimental/ExperimentalMidiPattern.h"
#include "ui/experimental/ExperimentalPianoRollView.h"

#include <juce_gui_basics/juce_gui_basics.h>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <vector>

/// Test view into the roll's binding (the roll declares this name a friend).
struct MidiEditorProductionFlowAccess
{
    static InstrumentMidiClip* activeClip(const ExperimentalPianoRollView& r) { return r.timelineClip_; }
    static InstrumentTrackController* activeController(const ExperimentalPianoRollView& r)
    {
        return r.instrumentTrackController_;
    }
    static TrackId boundTrack(const ExperimentalPianoRollView& r) { return r.boundTrackId_; }
    static int cohortSize(const ExperimentalPianoRollView& r) { return (int)r.cohort_.size(); }
    static juce::Rectangle<int> grid(const ExperimentalPianoRollView& r) { return r.gridBounds(); }
    static std::optional<juce::Rectangle<float>> noteBounds(const ExperimentalPianoRollView& r, const int index)
    {
        return r.getTimelineNoteVisualBounds(index);
    }
};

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
constexpr int kBlock = 256;

class TestInstrument final : public juce::AudioPluginInstance
{
public:
    TestInstrument()
        : juce::AudioPluginInstance(BusesProperties().withOutput("Out", juce::AudioChannelSet::stereo(), true))
    {
    }
    void fillInPluginDescription(juce::PluginDescription& d) const override
    {
        d.name = "TestTone";
        d.pluginFormatName = "Test";
        d.isInstrument = true;
    }
    const juce::String getName() const override { return "TestTone"; }
    void prepareToPlay(double, int) override {}
    void releaseResources() override {}
    void processBlock(juce::AudioBuffer<float>& b, juce::MidiBuffer&) override { b.clear(); }
    juce::AudioProcessorEditor* createEditor() override { return nullptr; }
    bool hasEditor() const override { return false; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}
    void getStateInformation(juce::MemoryBlock&) override {}
    void setStateInformation(const void*, int) override {}
    bool isBusesLayoutSupported(const BusesLayout& l) const override
    {
        return l.getMainOutputChannelSet() == juce::AudioChannelSet::stereo();
    }
};

struct Sink final : ExperimentalInstrumentHost::MidiDeliveryCaptureSink
{
    int ons = 0;
    int offs = 0;
    int lastNote = -1;
    void onMidiBlockDelivered(const juce::MidiBuffer& merged, int) override
    {
        for (const auto meta : merged)
        {
            const auto m = meta.getMessage();
            if (m.isNoteOn(true))
            {
                ++ons;
                lastNote = m.getNoteNumber();
            }
            else if (m.isNoteOff(true))
            {
                ++offs;
            }
        }
    }
    void clear() { ons = offs = 0; lastNote = -1; }
};

void pump(const int ms)
{
    juce::MessageManager::getInstance()->runDispatchLoopUntil(ms);
}

juce::File tempDir()
{
    const juce::File d = juce::File::getSpecialLocation(juce::File::tempDirectory).getChildFile("dal-editor-rebind-tests");
    (void)d.createDirectory();
    return d;
}

juce::MouseEvent mouse(juce::Component& c, const juce::Point<float> p, const juce::Point<float> down,
                       const juce::ModifierKeys mods, const int clicks, const bool dragged)
{
    const auto now = juce::Time::getCurrentTime();
    return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), p, mods, 0.f, 0.f, 0.f, 0.f, 0.f, &c, &c,
                            now, down, now, clicks, dragged);
}

ExperimentalPianoRollView* findRoll(juce::Component& root)
{
    if (auto* r = dynamic_cast<ExperimentalPianoRollView*>(&root))
    {
        return r;
    }
    for (int i = 0; i < root.getNumChildComponents(); ++i)
    {
        if (auto* r = findRoll(*root.getChildComponent(i)))
        {
            return r;
        }
    }
    return nullptr;
}

void collectText(juce::Component& root, juce::String& out)
{
    if (auto* l = dynamic_cast<juce::Label*>(&root))
    {
        out << l->getText() << " | ";
    }
    if (auto* t = dynamic_cast<juce::TextEditor*>(&root))
    {
        out << t->getText() << " | ";
    }
    for (int i = 0; i < root.getNumChildComponents(); ++i)
    {
        collectText(*root.getChildComponent(i), out);
    }
}

struct Harness
{
    static constexpr std::int64_t kExtent = 30000000;
    Session session;
    Transport transport;
    TimelineViewportModel viewport;
    juce::AudioDeviceManager deviceManager;
    RecorderService recorder;
    LatencySettingsStore latencyStore { deviceManager, tempDir().getChildFile("latency.xml") };
    AudioWaveformCache waveformCache;
    PlaybackEngine engine;
    PluginInsertHost plugins;
    std::unique_ptr<UndoRedoCoordinator> undo;
    std::unique_ptr<InstrumentRuntimeCoordinator> runtime;
    std::unique_ptr<InspectorView> inspector;
    std::unique_ptr<TrackLanesView> lanes;
    std::unique_ptr<InstrumentTimelineRowCoordinator> rows;
    std::unique_ptr<ExperimentalMidiEditorWindow> editorWindow;
    std::unique_ptr<MidiEditorPresenter> presenter;
    std::unique_ptr<ClipPasteboardController> clipboard;
    TrackId trackA = kInvalidTrackId;
    TrackId trackB = kInvalidTrackId;
    Sink sinkA;
    Sink sinkB;
    bool rowsReady = false;
    std::vector<juce::String> labels;

    Harness()
        : engine(transport, session, nullptr, nullptr, nullptr)
    {
        viewport.setSamplesPerPixelIfUnset(200.0);
        session.setArrangementExtentSamples(kExtent);
        SnapSettings snap;
        snap.enabled = false;
        session.setArrangementSnapSettings(snap);
        inspector = std::make_unique<InspectorView>(session);
        lanes = std::make_unique<TrackLanesView>(session, transport, viewport, deviceManager, recorder, latencyStore,
                                                 waveformCache);
        runtime = std::make_unique<InstrumentRuntimeCoordinator>(
            session, engine, InstrumentRuntimeCoordinator::Callbacks { {}, [this] {
                                                                          if (rowsReady && rows != nullptr)
                                                                          {
                                                                              rows->syncInstrumentTimelineRowAttachmentToSession();
                                                                          }
                                                                      } });

        UndoRedoCoordinator::Callbacks u;
        u.buildSortedInstrumentMusicalUndoSnapshot = [this] {
            const auto snapNow = session.loadSessionSnapshotForAudioThread();
            return mini_daw_app_transport::buildSortedInstrumentMusicalUndoSnapshot(
                *snapNow, mini_daw_app_transport::InstrumentMusicalUndoSnapshotCallbacks {
                              [this](const TrackId t) { return runtime->getMidiClipControllerForTrack(t); } });
        };
        u.stableSortInstrumentMusicalUndoVector = [](std::vector<ProjectFileExperimentalInstrumentTrackV1>& v) {
            mini_daw_app_transport::stableSortInstrumentMusicalUndoVector(v);
        };
        u.applyInstrumentMusicalUndoVectorToAllKeyedAndStaging
            = [this](const std::vector<ProjectFileExperimentalInstrumentTrackV1>& t) {
                  runtime->applyInstrumentMusicalUndoVectorToAllKeyedAndStaging(t);
              };
        // Same two editor hooks as MainAppWindow.
        u.rebindMidiEditorAfterInstrumentMusicalUndo = [this] {
            if (presenter != nullptr)
            {
                presenter->rebindAfterInstrumentMusicalUndo();
            }
        };
        u.reconcileMidiEditorAfterInstrumentEdit = [this] {
            if (presenter != nullptr)
            {
                presenter->detachOpenEditorIfBoundClipMissing();
            }
        };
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
        rc.executeUndoableInstrumentEdit = [this](const juce::String& l, std::function<bool()> m) {
            undo->executeUndoableInstrumentEdit(l, std::move(m));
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
        rc.openMidiEditorForInstrumentClip = [this](const TrackId t, const InstrumentMidiClipId c) {
            presenter->openMidiEditorForInstrumentClip(t, c);
        };
        rc.openMidiEditorForInstrumentClips
            = [this](const TrackId t, const InstrumentMidiClipId c,
                     const std::vector<std::pair<TrackId, InstrumentMidiClipId>>& m) {
                  presenter->openMidiEditorForInstrumentClips(t, c, m);
              };
        rows = std::make_unique<InstrumentTimelineRowCoordinator>(session, transport, *lanes, *inspector, viewport,
                                                                  *runtime, std::move(rc));
        rowsReady = true;
        lanes->setArrangementInteractionPeers(rows.get(), runtime.get());
        lanes->setActiveEditToolProvider([] { return EditTool::Pointer; });

        MidiEditorPresenter::Callbacks pc;
        pc.getInstrumentControllerForTrack = [this](const TrackId t) { return runtime->getMidiClipControllerForTrack(t); };
        pc.getInstrumentHostForTrack = [this](const TrackId t) { return runtime->getInstrumentHostForTrack(t); };
        pc.executeUndoableInstrumentEdit = [this](const juce::String& l, std::function<bool()> m) {
            labels.push_back(l);
            undo->executeUndoableInstrumentEdit(l, std::move(m));
        };
        pc.invokeUndo = [this] { undo->invokeUndoFromWindowShortcut(); };
        pc.invokeRedo = [this] { undo->invokeRedoFromWindowShortcut(); };
        pc.invokePlayPauseToggle = [] {};
        pc.invokeStopOrSeek = [] {};
        pc.invokeRecordToggle = [] {};
        pc.invokeJumpToLeftLocator = [] {};
        pc.isCountInActive = [] { return false; };
        pc.isUiInputBlockedByRecording = [] { return false; };
        pc.repaintInstrumentTrackRows = [] {};
        pc.refreshInstrumentUi = [] {};
        pc.applyInstrumentClipTimelineSampleRate = [](double) {};
        pc.syncArrangementSnapToolbarFromSession = [] {};
        presenter = std::make_unique<MidiEditorPresenter>(transport, session, deviceManager, recorder, viewport,
                                                          editorWindow, std::move(pc));

        ClipPasteboardController::Callbacks cc;
        cc.isRecording = [] { return false; };
        cc.isCountInActive = [] { return false; };
        cc.executeUndoableArrangementEdit = [this](const juce::String& l, std::function<bool()> m) {
            labels.push_back(l);
            undo->executeUndoableArrangementEdit(l, std::move(m));
        };
        cc.getInstrumentControllerForTrack = [this](const TrackId t) { return runtime->getMidiClipControllerForTrack(t); };
        cc.syncViewportFromSession = [] {};
        cc.refreshInstrumentArrangementUi = [this] { rows->syncInstrumentTimelineRowAttachmentToSession(); };
        cc.noteArrangementSelectionUndo = [this](ArrangementSelectionUndoSides s) {
            undo->noteArrangementSelectionForCurrentEdit(std::move(s));
        };
        clipboard = std::make_unique<ClipPasteboardController>(session, transport, *lanes, std::move(cc));

        trackA = session.appendExperimentalInstrumentShellTrack("Drums").value_or(kInvalidTrackId);
        trackB = session.appendExperimentalInstrumentShellTrack("Drums copy").value_or(kInvalidTrackId);
        for (const TrackId t : { trackA, trackB })
        {
            auto [host, ctl] = runtime->getOrCreateInstrumentRuntimeForTrack(t);
            expect(ctl != nullptr && ctl->bootstrapGrooveAgentShellForSessionTrack(t), "Groove Agent shell");
            ctl->setTimelineSampleRate(kRate);
            ExperimentalInstrumentHost* h = runtime->getInstrumentHostForTrack(t);
            expect(h != nullptr, "host exists");
            h->prepareForDevice(kRate, kBlock);
            expect(h->installInstrumentInstanceForTests(std::make_unique<TestInstrument>()), "test instrument installed");
            ctl->syncShellWithHostState();
            expect(h->hasInstrument(), "the host holds the test instrument");
        }
        runtime->getInstrumentHostForTrack(trackA)->installMidiDeliveryCaptureSinkForTests(&sinkA);
        runtime->getInstrumentHostForTrack(trackB)->installMidiDeliveryCaptureSinkForTests(&sinkB);
        lanes->setSize(1600, 700);
        lanes->syncTracksFromSession();
        rows->syncInstrumentTimelineRowAttachmentToSession();
        lanes->resized();
    }

    ~Harness()
    {
        for (const TrackId t : { trackA, trackB })
        {
            if (auto* h = runtime->getInstrumentHostForTrack(t))
            {
                h->installMidiDeliveryCaptureSinkForTests(nullptr);
            }
        }
        editorWindow.reset();
        presenter.reset();
        clipboard.reset();
        lanes.reset();
        rows.reset();
        runtime.reset();
    }

    InstrumentTrackController& ctl(const TrackId t) { return *runtime->getMidiClipControllerForTrack(t); }
    ExperimentalInstrumentHost& host(const TrackId t) { return *runtime->getInstrumentHostForTrack(t); }

    juce::Component* laneOf(const TrackId t)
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
        const int index = t == trackA ? 0 : 1;
        return index < (int)out.size() ? out[(size_t)index] : nullptr;
    }

    [[nodiscard]] float xOf(const std::int64_t sample) const
    {
        return (float)((double)(sample - viewport.getVisibleStartSamples()) / viewport.getSamplesPerPixel());
    }

    /// A real double-click: press + release (first click), then the double-click.
    void doubleClickEvent(const TrackId t, const std::int64_t sample)
    {
        juce::Component* lane = laneOf(t);
        const juce::Point<float> p { xOf(sample), lane->getHeight() * 0.6f };
        lane->mouseDown(mouse(*lane, p, p, juce::ModifierKeys::leftButtonModifier, 1, false));
        lane->mouseUp(mouse(*lane, p, p, juce::ModifierKeys(), 1, false));
        lane->mouseDown(mouse(*lane, p, p, juce::ModifierKeys::leftButtonModifier, 2, false));
        lane->mouseUp(mouse(*lane, p, p, juce::ModifierKeys(), 2, false));
        lane->mouseDoubleClick(mouse(*lane, p, p, juce::ModifierKeys(), 2, false));
        pump(30);
    }

    void clickEmpty(const TrackId t, const std::int64_t sample)
    {
        juce::Component* lane = laneOf(t);
        const juce::Point<float> p { xOf(sample), lane->getHeight() * 0.6f };
        lane->mouseDown(mouse(*lane, p, p, juce::ModifierKeys::leftButtonModifier, 1, false));
        lane->mouseUp(mouse(*lane, p, p, juce::ModifierKeys(), 1, false));
    }

    ExperimentalPianoRollView* roll()
    {
        return editorWindow != nullptr && editorWindow->getContentComponent() != nullptr
                   ? findRoll(*editorWindow->getContentComponent())
                   : nullptr;
    }

    juce::String editorText()
    {
        juce::String s;
        if (editorWindow != nullptr && editorWindow->getContentComponent() != nullptr)
        {
            collectText(*editorWindow->getContentComponent(), s);
        }
        return s;
    }

    std::vector<ArrangementEventId> selection()
    {
        std::vector<ArrangementEventId> s;
        lanes->copyArrangementEventSelection(s);
        return s;
    }

    void drainBoth()
    {
        for (const TrackId t : { trackA, trackB })
        {
            ExperimentalInstrumentHost& h = host(t);
            h.audioThread_beginAudioBlock(kBlock);
            float l[kBlock] {};
            float r[kBlock] {};
            float* ch[] = { l, r };
            h.audioThread_processBlockAndAddToOutputs(ch, 2, kBlock);
        }
    }
};

TimelineMidiNote drum(const int pitch, const std::int64_t tick)
{
    TimelineMidiNote n;
    n.midiNote = pitch;
    n.startTick = tick;
    n.durationTicks = 240;
    n.velocity = 100;
    n.channel = 10;
    return n;
}

InstrumentMidiClipId addBeat(Harness& h, const TrackId t, const std::int64_t start, const juce::String& name)
{
    InstrumentTrackController& c = h.ctl(t);
    const InstrumentMidiClipId id
        = c.appendImportedTimelineMidiClipAtSamples({ drum(36, 0), drum(38, 960), drum(42, 1920) }, start, name);
    if (auto* clip = c.getClipById(id))
    {
        clip->pattern.bpm = 120.0;
        clip->lengthSamples = 96000;
        c.notifyClipPatternMutated(id);
    }
    h.lanes->syncTracksFromSession();
    h.rows->syncInstrumentTimelineRowAttachmentToSession();
    h.lanes->resized();
    return id;
}

/// The header's name click on an instrument row (`InstrumentTimelineRowCoordinator`
/// `onActivateName`): the row becomes the active track and its controller the active one.
void activateLikeHeaderClick(Harness& h, const TrackId t)
{
    h.runtime->deactivateAllKeyedAndStagingControllers();
    h.session.setActiveTrack(t);
    h.ctl(t).setActive(true);
}

[[nodiscard]] juce::String noteText(const InstrumentMidiClip& c)
{
    juce::String s;
    for (const auto& n : c.pattern.timelineNotes)
    {
        s << n.midiNote << "@" << (juce::int64)n.startTick << " ";
    }
    return s;
}

[[nodiscard]] bool selectionIs(Harness& h, const std::vector<ArrangementEventId>& want)
{
    auto got = h.selection();
    auto w = want;
    const auto key = [](const ArrangementEventId& a, const ArrangementEventId& b) {
        return std::tie(a.trackId, a.eventId) < std::tie(b.trackId, b.eventId);
    };
    std::sort(got.begin(), got.end(), key);
    std::sort(w.begin(), w.end(), key);
    return got == w;
}

/// Drag note `pitch` of the editor's active event by `dx` pixels with a plain left drag.
/// Returns the audition note-ons the press produced per host.
std::pair<int, int> dragNoteInEditor(Harness& h, const int pitch, const float dx)
{
    auto* r = h.roll();
    if (r == nullptr)
    {
        return { -1, -1 };
    }
    (void)r->createComponentSnapshot(r->getLocalBounds(), false, 1.0f);
    pump(20);
    const InstrumentMidiClip* bound = MidiEditorProductionFlowAccess::activeClip(*r);
    int index = -1;
    for (int i = 0; bound != nullptr && i < (int)bound->pattern.timelineNotes.size(); ++i)
    {
        if (bound->pattern.timelineNotes[(size_t)i].midiNote == pitch)
        {
            index = i;
        }
    }
    const auto nb = MidiEditorProductionFlowAccess::noteBounds(*r, index);
    if (!nb.has_value())
    {
        return { -1, -1 };
    }
    h.drainBoth();
    h.sinkA.clear();
    h.sinkB.clear();
    const auto p = nb->getCentre();
    r->mouseDown(mouse(*r, p, p, juce::ModifierKeys::leftButtonModifier, 1, false));
    h.drainBoth();
    const std::pair<int, int> ons { h.sinkA.ons, h.sinkB.ons };
    const auto to = p.translated(dx, 0.0f);
    r->mouseDrag(mouse(*r, to, p, juce::ModifierKeys::leftButtonModifier, 1, true));
    r->mouseUp(mouse(*r, to, p, juce::ModifierKeys(), 1, false));
    pump(950);
    h.drainBoth();
    return ons;
}

// -----------------------------------------------------------------------------
// Single event: Copy on A with the editor open on it → header-activate B → Paste → edit it.
// -----------------------------------------------------------------------------
void testCopyPasteToAnotherTrackSingle()
{
    Harness h;
    const InstrumentMidiClipId src = addBeat(h, h.trackA, 0, "Beat");
    const juce::String srcNotes = noteText(*h.ctl(h.trackA).getClipById(src));
    h.doubleClickEvent(h.trackA, 12000);
    expect(h.roll() != nullptr && MidiEditorProductionFlowAccess::boundTrack(*h.roll()) == h.trackA,
           "the editor opens on A's event");
    h.clipboard->invokeCopySelectedClipFromWindowShortcut();
    activateLikeHeaderClick(h, h.trackB);
    const int undoBefore = h.undo->undoStackSizeForDiagnostics();
    h.clipboard->invokePasteClipFromWindowShortcut();
    pump(30);

    expect(h.ctl(h.trackB).getClips().size() == 1, "paste lands on the track chosen after copying (B)");
    expect(h.ctl(h.trackA).getClips().size() == 1, "nothing is pasted onto the source track");
    expect(h.undo->undoStackSizeForDiagnostics() == undoBefore + 1, "the paste is one undo step");
    if (h.ctl(h.trackB).getClips().empty())
    {
        return;
    }
    const InstrumentMidiClipId pasted = h.ctl(h.trackB).getClips().back()->id;
    expect(selectionIs(h, { { ArrangementEventKind::MidiClip, h.trackB, pasted } }),
           "after paste only the pasted event is selected (the open editor does not re-select its event)");
    expect(MidiEditorProductionFlowAccess::boundTrack(*h.roll()) == h.trackA
               && MidiEditorProductionFlowAccess::activeClip(*h.roll()) == h.ctl(h.trackA).getClipById(src),
           "the editor stays on the event it was opened on");

    // Edit the pasted event: double-click it with the editor still open.
    h.doubleClickEvent(h.trackB, 12000);
    auto* r = h.roll();
    expect(r != nullptr && MidiEditorProductionFlowAccess::boundTrack(*r) == h.trackB
               && MidiEditorProductionFlowAccess::activeController(*r) == &h.ctl(h.trackB)
               && MidiEditorProductionFlowAccess::activeClip(*r) == h.ctl(h.trackB).getClipById(pasted)
               && MidiEditorProductionFlowAccess::cohortSize(*r) == 1,
           "the editor is bound to B's pasted event only (track, controller, clip)");
    expect(h.editorWindow->getName().contains("Drums copy"), "the title names track B");

    // Audition + a plain drag of note 38.
    const auto ons = dragNoteInEditor(h, 38, 12.0f);
    expect(ons.first == 0 && ons.second == 1, "audition note-on goes to B's instrument only");
    expect(h.sinkA.offs == 0 && h.sinkB.offs >= 1, "the matching note-off goes to B as well");
    const InstrumentMidiClip* b = h.ctl(h.trackB).getClipById(pasted);
    expect(b != nullptr && b->pattern.timelineNotes.size() == 3, "the drag does not add a note");
    int moved38 = 0;
    for (const auto& n : b->pattern.timelineNotes)
    {
        moved38 += (n.midiNote == 38 && n.startTick > 960) ? 1 : 0;
    }
    expect(moved38 == 1, "note 38 moved in B's event");
    expect(noteText(*h.ctl(h.trackA).getClipById(src)) == srcNotes, "the source event is unchanged");
    const auto bake = h.ctl(h.trackB).loadRenderSnapshotForAudioThread();
    int audible38 = 0;
    for (const auto& n : bake->notes)
    {
        audible38 += n.midiNote == 38 ? 1 : 0;
        expect(!(n.midiNote == 38 && n.absSample == 24000), "no note 38 is left at its old place");
    }
    expect(audible38 == 1 && bake->notes.size() == 3, "B plays the moved note once, and nothing extra");
    expect(h.labels.back() == "Move MIDI note", "the drag is one undo step");

    h.undo->invokeUndoFromWindowShortcut();
    b = h.ctl(h.trackB).getClipById(pasted);
    expect(b != nullptr && noteText(*b) == srcNotes, "undo puts the note back");
    expect(h.roll() != nullptr && MidiEditorProductionFlowAccess::activeClip(*h.roll()) == b,
           "after undo the editor is still bound to B's event");
    h.undo->invokeRedoFromWindowShortcut();
    b = h.ctl(h.trackB).getClipById(pasted);
    expect(b != nullptr && noteText(*b) != srcNotes && b->pattern.timelineNotes.size() == 3, "redo moves it again");

    // Undo the drag and the paste with the editor back on A's event (undoing a paste the editor is
    // showing detaches it with a native message box, which a console test cannot click).
    h.undo->invokeUndoFromWindowShortcut();
    h.doubleClickEvent(h.trackA, 12000);
    h.undo->invokeUndoFromWindowShortcut();
    expect(h.ctl(h.trackB).getClips().empty() && h.ctl(h.trackA).getClips().size() == 1,
           "undo of the paste removes the copy only");
    expect(noteText(*h.ctl(h.trackA).getClipById(src)) == srcNotes, "the source is still unchanged after undo");
    expect(h.roll() != nullptr && MidiEditorProductionFlowAccess::activeClip(*h.roll()) == h.ctl(h.trackA).getClipById(src),
           "the editor stays on A's event through the paste undo");
    expect(selectionIs(h, { { ArrangementEventKind::MidiClip, h.trackA, src } }), "undo restores the selection before the paste");
    h.undo->invokeRedoFromWindowShortcut();
    expect(h.ctl(h.trackB).getClips().size() == 1 && h.ctl(h.trackA).getClips().size() == 1,
           "redo pastes onto B again, not onto A");
}

// -----------------------------------------------------------------------------
// Several events: two events on A open together, copied together, pasted onto B.
// -----------------------------------------------------------------------------
void testCopyPasteToAnotherTrackMulti()
{
    Harness h;
    const InstrumentMidiClipId e1 = addBeat(h, h.trackA, 0, "Beat 1");
    const InstrumentMidiClipId e2 = addBeat(h, h.trackA, 120000, "Beat 2");
    h.lanes->setArrangementEventSelection({ { ArrangementEventKind::MidiClip, h.trackA, e1 },
                                            { ArrangementEventKind::MidiClip, h.trackA, e2 } });
    h.rows->openMidiEditorForSelectedClips(h.trackA, e1);
    expect(h.roll() != nullptr && MidiEditorProductionFlowAccess::cohortSize(*h.roll()) == 2, "two events open together");
    h.clipboard->invokeCopySelectedClipFromWindowShortcut();
    activateLikeHeaderClick(h, h.trackB);
    h.clipboard->invokePasteClipFromWindowShortcut();
    pump(30);
    expect(h.ctl(h.trackB).getClips().size() == 2 && h.ctl(h.trackA).getClips().size() == 2,
           "both events are pasted onto B, none onto A");
    if (h.ctl(h.trackB).getClips().size() != 2)
    {
        return;
    }
    const InstrumentMidiClipId p1 = h.ctl(h.trackB).getClips()[0]->id;
    const InstrumentMidiClipId p2 = h.ctl(h.trackB).getClips()[1]->id;
    expect(selectionIs(h, { { ArrangementEventKind::MidiClip, h.trackB, p1 }, { ArrangementEventKind::MidiClip, h.trackB, p2 } }),
           "after paste exactly the two pasted events are selected");
    h.doubleClickEvent(h.trackB, 12000);
    auto* r = h.roll();
    expect(r != nullptr && MidiEditorProductionFlowAccess::cohortSize(*r) == 2
               && MidiEditorProductionFlowAccess::boundTrack(*r) == h.trackB,
           "double-clicking a pasted event opens B's two events, not A's");
    const auto ons = dragNoteInEditor(h, 36, 12.0f);
    expect(ons.first == 0 && ons.second == 1, "audition of B's event goes to B");
    std::size_t notesB = 0;
    for (const auto& c : h.ctl(h.trackB).getClips())
    {
        notesB += c->pattern.timelineNotes.size();
    }
    std::size_t notesA = 0;
    for (const auto& c : h.ctl(h.trackA).getClips())
    {
        notesA += c->pattern.timelineNotes.size();
    }
    expect(notesB == 6 && notesA == 6, "the drag neither adds nor removes notes on either track");
}

// -----------------------------------------------------------------------------
// Unchanged rule: no other track chosen → paste in place on the same track (a copy on top).
// The open editor no longer re-selects its own (now covered) event.
// -----------------------------------------------------------------------------
void testPasteInPlaceKeepsSelection()
{
    Harness h;
    const InstrumentMidiClipId src = addBeat(h, h.trackA, 0, "Beat");
    h.doubleClickEvent(h.trackA, 12000);
    h.clipboard->invokeCopySelectedClipFromWindowShortcut();
    h.clipboard->invokePasteClipFromWindowShortcut();
    pump(30);
    expect(h.ctl(h.trackA).getClips().size() == 2 && h.ctl(h.trackB).getClips().empty(),
           "without choosing another track, MIDI paste stays on the source track (existing rule)");
    const InstrumentMidiClipId copy = h.ctl(h.trackA).getClips().back()->id;
    expect(copy != src && selectionIs(h, { { ArrangementEventKind::MidiClip, h.trackA, copy } }),
           "the pasted copy stays selected; the editor's event is not re-selected");
    h.doubleClickEvent(h.trackA, 12000);
    auto* r = h.roll();
    expect(r != nullptr && MidiEditorProductionFlowAccess::activeClip(*r) == h.ctl(h.trackA).getClipById(copy)
               && MidiEditorProductionFlowAccess::cohortSize(*r) == 1,
           "double-clicking the visible (topmost) copy edits the copy, not the covered source");
}

// -----------------------------------------------------------------------------
// Window placement groups: a group switch applies the editor part through the production
// presenter by stable track / event ids. Same event -> bounds only (same window, nothing
// re-created); closed -> hidden; deleted event or track -> skipped, nothing resurrected; another
// event -> the one editor rebinds (never a second window).
// -----------------------------------------------------------------------------
void testPlacementGroupEditor()
{
    Harness h;
    const InstrumentMidiClipId a = addBeat(h, h.trackA, 0, "Beat");
    const InstrumentMidiClipId b = addBeat(h, h.trackB, 0, "Other");
    h.doubleClickEvent(h.trackA, 12000);
    ExperimentalMidiEditorWindow* const first = h.editorWindow.get();
    expect(first != nullptr && first->isVisible() && first->getBoundInstrumentClipId() == std::optional<std::uint64_t>(a),
           "placement: the editor is open on event A");

    ProjectFileMainWindowBoundsV1 bounds;
    bounds.x = 120;
    bounds.y = 140;
    bounds.width = 900;
    bounds.height = 600;
    ProjectFileMidiEditorWorkspaceV1 onA;
    onA.open = true;
    onA.instrumentTrackId = (juce::int64)h.trackA;
    onA.clipId = (juce::int64)a;
    for (int i = 0; i < 5; ++i)
    {
        h.presenter->applyWindowPlacementGroup(&bounds, &onA);
        pump(5);
    }
    expect(h.editorWindow.get() == first && first->isVisible(),
           "placement: repeated switches to the same event keep the same editor window (no duplicate, no re-creation)");

    ProjectFileMidiEditorWorkspaceV1 closed;
    h.presenter->applyWindowPlacementGroup(&bounds, &closed);
    pump(5);
    expect(h.editorWindow.get() == first && !first->isVisible(), "placement: a group with the editor closed hides it");

    h.presenter->applyWindowPlacementGroup(&bounds, &onA);
    pump(10);
    expect(h.editorWindow.get() != nullptr && h.editorWindow->isVisible()
               && h.editorWindow->getBoundInstrumentClipId() == std::optional<std::uint64_t>(a),
           "placement: switching back opens the editor on event A again");

    const std::size_t clipsA = h.ctl(h.trackA).getClips().size();
    ProjectFileMidiEditorWorkspaceV1 deletedEvent = onA;
    deletedEvent.clipId = 987654;
    ExperimentalMidiEditorWindow* const before = h.editorWindow.get();
    h.presenter->applyWindowPlacementGroup(&bounds, &deletedEvent);
    pump(5);
    expect(h.editorWindow.get() == before && before->getBoundInstrumentClipId() == std::optional<std::uint64_t>(a)
               && h.ctl(h.trackA).getClips().size() == clipsA,
           "placement: a deleted event is skipped (no crash, nothing restored, editor left as it is)");
    ProjectFileMidiEditorWorkspaceV1 deletedTrack = onA;
    deletedTrack.instrumentTrackId = 424242;
    h.presenter->applyWindowPlacementGroup(&bounds, &deletedTrack);
    pump(5);
    expect(h.editorWindow.get() == before, "placement: a deleted track is skipped the same way");

    ProjectFileMidiEditorWorkspaceV1 onB;
    onB.open = true;
    onB.instrumentTrackId = (juce::int64)h.trackB;
    onB.clipId = (juce::int64)b;
    h.presenter->applyWindowPlacementGroup(&bounds, &onB);
    pump(10);
    expect(h.editorWindow.get() != nullptr && h.editorWindow->isVisible()
               && h.editorWindow->getBoundInstrumentClipId() == std::optional<std::uint64_t>(b),
           "placement: a group on another event rebinds the one editor to it");
    expect(h.ctl(h.trackA).getClips().size() == clipsA && h.ctl(h.trackB).getClips().size() == 1,
           "placement: no event is created or removed by group switches");
}

// -----------------------------------------------------------------------------
// Insert silence with the MIDI editor open on an event that crosses the insert position: the
// editor keeps its (left-part) event object through the command, undo and redo; no stale pointer,
// no extra cohort member, no ghost of the new right part.
// -----------------------------------------------------------------------------
void testInsertSilenceWithEditorOpen()
{
    Harness h;
    constexpr std::int64_t kBar = 96000;
    const InstrumentMidiClipId a = addBeat(h, h.trackA, 16 * kBar - 48000, "Across"); // [15.5 bars, 16.5 bars)
    h.presenter->openMidiEditorForInstrumentClip(h.trackA, a);
    pump(20);
    auto* r = h.roll();
    expect(r != nullptr && MidiEditorProductionFlowAccess::activeClip(*r) == h.ctl(h.trackA).getClipById(a),
           "insert silence: the editor is open on the event across bar 17");
    InsertSilenceCommand::Deps d;
    d.session = &h.session;
    d.undo = h.undo.get();
    d.clipControllerForTrack = [&h](const TrackId t) { return h.runtime->getMidiClipControllerForTrack(t); };
    d.isBlocked = [] { return false; };
    d.sampleRate = [] { return kRate; };
    d.seekPlayhead = [&h](const std::int64_t s) { h.transport.requestSeek(s); };
    InsertSilenceCommand cmd(std::move(d));
    const std::size_t clipsBefore = h.ctl(h.trackA).getClips().size();
    expect(cmd.run(17, 2) == InsertSilenceCommand::Result::inserted, "insert silence: 2 bars before bar 17 with the editor open");
    pump(20);
    r = h.roll();
    InstrumentMidiClip* left = h.ctl(h.trackA).getClipById(a);
    expect(r != nullptr && left != nullptr && MidiEditorProductionFlowAccess::activeClip(*r) == left
               && MidiEditorProductionFlowAccess::cohortSize(*r) == 1 && left->lengthSamples == 48000
               && h.ctl(h.trackA).getClips().size() == clipsBefore + 1,
           "insert silence: the editor stays on the left part (same object), the right part is not added to it");
    h.undo->invokeUndoFromWindowShortcut();
    pump(20);
    r = h.roll();
    left = h.ctl(h.trackA).getClipById(a);
    expect(r != nullptr && left != nullptr && MidiEditorProductionFlowAccess::activeClip(*r) == left
               && left->lengthSamples == 96000 && h.ctl(h.trackA).getClips().size() == clipsBefore,
           "insert silence: undo restores the event and the editor is bound to the restored object");
    h.undo->invokeRedoFromWindowShortcut();
    pump(20);
    r = h.roll();
    left = h.ctl(h.trackA).getClipById(a);
    expect(r != nullptr && left != nullptr && MidiEditorProductionFlowAccess::activeClip(*r) == left
               && left->lengthSamples == 48000 && h.ctl(h.trackA).getClips().size() == clipsBefore + 1,
           "insert silence: redo again, the editor follows the live object");
}

// -----------------------------------------------------------------------------
// Keep on top: a real main window as owner, the production presenter + editor window.
// -----------------------------------------------------------------------------
struct OwnerWindow final : juce::DocumentWindow
{
    explicit OwnerWindow(const juce::String& name, const int x)
        : DocumentWindow(name, juce::Colours::darkgrey, DocumentWindow::allButtons, true)
    {
        setUsingNativeTitleBar(true);
        setResizable(true, false);
        setBounds(x, 120, 520, 360);
    }
    void closeButtonPressed() override {}
};

bool anyToolbarOverlap(juce::Button& pin)
{
    juce::Component* parent = pin.getParentComponent();
    if (parent == nullptr || pin.getBounds().isEmpty() || !parent->getLocalBounds().contains(pin.getBounds()))
    {
        return true;
    }
    for (int i = 0; i < parent->getNumChildComponents(); ++i)
    {
        juce::Component* c = parent->getChildComponent(i);
        if (c != &pin && c->isVisible() && c->getHeight() <= 40 && c->getBounds().intersects(pin.getBounds()))
        {
            return true;
        }
    }
    return false;
}

void testKeepOnTop()
{
    Harness h;
    OwnerWindow mainWindow("DAL main (test)", 80);
    mainWindow.setVisible(true);
    h.presenter->setKeepOnTopOwnerProvider([&mainWindow]() -> juce::Component* { return &mainWindow; });
    const InstrumentMidiClipId a = addBeat(h, h.trackA, 0, "A");
    const InstrumentMidiClipId b = addBeat(h, h.trackB, 48000, "B");

    // Default off, also for an older project file without the field.
    expect(!h.presenter->keepOnTop(), "keep on top: off by default");
    {
        const juce::File legacy = tempDir().getChildFile("keep-on-top-legacy.dalproj");
        ProjectFileMidiEditorWorkspaceV1 ws;
        ws.open = false;
        expect(h.session.saveProjectToFile(h.transport, legacy, kRate, nullptr, {}, false, "1_4", std::nullopt, std::nullopt, ws).wasOk(),
               "keep on top: a project without the field is written");
        juce::String json = legacy.loadFileAsString();
        expect(!json.contains("keepOnTop"), "keep on top: off is not written (older files have no field)");
        ProjectFileV1 read;
        expect(readProjectFile(legacy, read).wasOk() && !read.midiEditorWorkspace.keepOnTop, "keep on top: absent field reads as off");
        h.presenter->setMidiEditorWindowBoundsFromLoadedProject(read);
        expect(!h.presenter->keepOnTop(), "keep on top: an older project opens with it off");
    }

    // Closed editor: set on, then open later -> applied, owned natively, not globally topmost.
    h.presenter->setKeepOnTop(true);
    expect(h.editorWindow == nullptr, "keep on top: setting it never opens the editor");
    h.presenter->openMidiEditorForInstrumentClip(h.trackA, a);
    pump(60);
    ExperimentalMidiEditorWindow* first = h.editorWindow.get();
    expect(first != nullptr && first->isKeepOnTop() && first->keepOnTopButtonForTests() != nullptr
               && first->keepOnTopButtonForTests()->getToggleState(),
           "keep on top: an editor opened later starts with the pin on");
    expect(first != nullptr && first->isKeptInFrontOfOwnerNatively(), "keep on top (Windows): the editor is an owned window of the main window");
    expect(first != nullptr && !window_ownership::isGloballyTopmost(*first), "keep on top (Windows): not a global always-on-top window");

    // Real window order: the main window is clicked (activated) -> the editor stays in front.
    mainWindow.toFront(true);
    pump(120);
    expect(first != nullptr && window_ownership::isAbove(*first, mainWindow),
           "window order (Windows): after activating the main window the editor is still in front of it");
    std::printf("       foreground is main window: %s\n",
                window_ownership::foregroundWindowHandle() == window_ownership::nativeHandleOf(mainWindow) ? "yes" : "no (OS foreground lock)");
    expect(first != nullptr && !first->isActiveWindow(), "focus: the editor did not take activation back from the main window");

    // Another (unowned) top-level window, like another program: it covers both.
    {
        OwnerWindow other("Other program (test)", 140);
        other.setVisible(true);
        other.toFront(true);
        pump(120);
        expect(first != nullptr && window_ownership::isAbove(other, *first) && window_ownership::isAbove(other, mainWindow),
               "window order (Windows): another window brought forward covers both DAL windows");
        // Back to DAL: the editor is again in front of the main window.
        mainWindow.toFront(true);
        pump(120);
        expect(first != nullptr && window_ownership::isAbove(*first, mainWindow) && window_ownership::isAbove(mainWindow, other),
               "window order (Windows): back to DAL, the main window is in front of the other window and the editor in front of it");
    }

    // A DAL dialog is not hidden behind the editor.
    {
        auto* dialog = new juce::AlertWindow("Dialog (test)", "A DAL message", juce::MessageBoxIconType::InfoIcon);
        dialog->addButton("OK", 1);
        dialog->enterModalState(true, nullptr, true);
        pump(120);
        expect(first != nullptr && window_ownership::isAbove(*dialog, *first), "dialogs (Windows): a DAL dialog shows in front of the editor");
        dialog->exitModalState(0);
        pump(60);
    }

    // Minimise and restore the main window: the owned editor goes and comes back with it.
    mainWindow.setMinimised(true);
    pump(200);
    expect(first != nullptr && !window_ownership::isNativeWindowVisible(*first), "minimise (Windows): the editor is hidden with the minimised main window");
    mainWindow.setMinimised(false);
    pump(200);
    expect(first != nullptr && window_ownership::isNativeWindowVisible(*first) && window_ownership::isAbove(*first, mainWindow),
           "restore (Windows): the editor comes back in front of the main window");

    // Close and reopen the editor: same window, still on and owned.
    first->closeButtonPressed();
    pump(60);
    h.presenter->openMidiEditorForInstrumentClip(h.trackA, a);
    pump(60);
    expect(h.editorWindow != nullptr && h.editorWindow->isKeepOnTop() && h.editorWindow->isKeptInFrontOfOwnerNatively(),
           "close / reopen: still kept on top");

    // Event switch (the editor window is re-created) and undo / redo re-binding keep the state.
    h.presenter->openMidiEditorForInstrumentClip(h.trackB, b);
    pump(60);
    expect(h.editorWindow != nullptr && h.editorWindow->isKeepOnTop() && h.editorWindow->isKeptInFrontOfOwnerNatively(),
           "event switch: still kept on top");
    h.ctl(h.trackB).setSelectedClipIdsExclusive(b);
    h.undo->executeUndoableInstrumentEdit("rename", [&] { return h.ctl(h.trackB).renameInstrumentMidiClip(b, "B2"); });
    h.undo->invokeUndoFromWindowShortcut();
    pump(60);
    h.undo->invokeRedoFromWindowShortcut();
    pump(60);
    expect(h.editorWindow != nullptr && h.editorWindow->isKeepOnTop() && h.presenter->keepOnTop(), "undo / redo re-binding: still kept on top");
    int editorWindows = 0;
    for (int i = 0; i < juce::Desktop::getInstance().getNumComponents(); ++i)
    {
        editorWindows += dynamic_cast<ExperimentalMidiEditorWindow*>(juce::Desktop::getInstance().getComponent(i)) != nullptr ? 1 : 0;
    }
    expect(editorWindows == 1, "no duplicate editor windows");

    // The pin itself: a user click turns it off (presenter follows), back to a normal window.
    juce::Button* pin = h.editorWindow->keepOnTopButtonForTests();
    pin->triggerClick();
    pump(60);
    expect(!h.presenter->keepOnTop() && !h.editorWindow->isKeepOnTop()
               && window_ownership::ownerHandleOf(*h.editorWindow) == nullptr,
           "pin click off: normal window again (no owner)");
    mainWindow.toFront(true);
    pump(120);
    expect(window_ownership::isAbove(mainWindow, *h.editorWindow), "pin off (Windows): the main window can cover the editor again");
    const auto boundsBefore = h.editorWindow->getBounds();
    pin->triggerClick();
    pump(60);
    expect(h.presenter->keepOnTop() && h.editorWindow->getBounds() == boundsBefore,
           "pin click on: no move / resize, presenter remembers it");
    expect(pin->getTooltip() == "Keep on top" && !pin->getWantsKeyboardFocus(), "pin: tooltip, never takes keyboard focus");
    h.editorWindow->setSize(260, 420);
    pump(40);
    expect(!anyToolbarOverlap(*pin), "narrow editor: the pin is laid out on the top row without overlapping controls");

    // Save / reopen through the project workspace.
    {
        const auto ws = h.presenter->getMidiEditorWorkspaceForProjectSave();
        const juce::File file = tempDir().getChildFile("keep-on-top.dalproj");
        expect(ws.has_value() && ws->keepOnTop
                   && h.session.saveProjectToFile(h.transport, file, kRate, nullptr, {}, false, "1_4", std::nullopt, std::nullopt, ws).wasOk(),
               "save: the workspace carries keep on top");
        ProjectFileV1 read;
        expect(readProjectFile(file, read).wasOk() && read.midiEditorWorkspace.keepOnTop, "reopen: read back on");
        h.presenter->setKeepOnTop(false);
        h.presenter->setMidiEditorWindowBoundsFromLoadedProject(read);
        expect(h.presenter->keepOnTop() && h.editorWindow->isKeepOnTop(), "reopen: applied to the presenter and the open editor");
    }

    // Two placement groups with different pin states: +, switch, no overwrite of the group left.
    {
        UiLayoutSettingsStore store(tempDir().getChildFile("keep-on-top-ui-layout.xml"));
        WindowPlacementGroupsCoordinator groups(
            store,
            WindowPlacementGroupsCoordinator::Callbacks{
                [&h] {
                    WindowPlacementGroupSet::Group g;
                    g.hasMidiEditorWorkspace = true;
                    g.midiEditorWorkspace = h.presenter->getMidiEditorWorkspaceForProjectSave().value_or(ProjectFileMidiEditorWorkspaceV1{});
                    g.midiEditorWorkspace.keepOnTop = h.presenter->keepOnTop();
                    return g;
                },
                [&h](const WindowPlacementGroupSet::Group& g) {
                    h.presenter->applyWindowPlacementGroup(nullptr, g.hasMidiEditorWorkspace ? &g.midiEditorWorkspace : nullptr);
                },
                [] {},
                [] {} });
        h.presenter->setKeepOnTop(true);
        groups.resetForNewProject(); // group 1: on (editor open)
        h.presenter->setKeepOnTop(false);
        const int two = groups.createGroupFromDisplayed(); // group 2: off ("+" captures the pin)
        expect(two == 2 && !groups.groups().find(2)->midiEditorWorkspace.keepOnTop && groups.groups().find(1)->midiEditorWorkspace.keepOnTop,
               "groups: + captures the current pin state; group 1 keeps its own");
        h.presenter->setKeepOnTop(true); // displayed change in group 2, not saved
        (void)groups.selectGroup(1);
        pump(60);
        expect(h.presenter->keepOnTop() && h.editorWindow != nullptr && h.editorWindow->isKeepOnTop()
                   && !groups.groups().find(2)->midiEditorWorkspace.keepOnTop,
               "groups: switching to 1 restores on; group 2 was not overwritten by the unsaved change");
        (void)groups.selectGroup(2);
        pump(60);
        expect(!h.presenter->keepOnTop() && h.editorWindow != nullptr && !h.editorWindow->isKeepOnTop()
                   && h.editorWindow->isVisible(),
               "groups: switching to 2 restores off; visibility handled separately (editor stays open)");
        // A group with the editor closed but keep on top on: switching closes it, keeps the state.
        WindowPlacementGroupSet::Group closedOn;
        closedOn.hasMidiEditorWorkspace = true;
        closedOn.midiEditorWorkspace.open = false;
        closedOn.midiEditorWorkspace.keepOnTop = true;
        h.presenter->applyWindowPlacementGroup(nullptr, &closedOn.midiEditorWorkspace);
        pump(60);
        expect(h.presenter->keepOnTop() && (h.editorWindow == nullptr || !h.editorWindow->isVisible()),
               "groups: a closed-editor group sets the pin without opening the editor");
    }
    if (h.editorWindow != nullptr)
    {
        h.editorWindow->setKeepOnTop(false);
    }
    h.editorWindow.reset(); // the editor goes before its owner
}

// -----------------------------------------------------------------------------
// Merge events with the MIDI editor open on one of the merged events: the editor re-binds to the
// merged event; undo re-binds to the original halves, redo to the merged event again.
// -----------------------------------------------------------------------------
void testMergeWithEditorOpen()
{
    Harness h;
    std::vector<juce::String> messages;
    ArrangementMergeCoordinator::Callbacks mc;
    mc.isEditBlocked = [] { return false; };
    mc.executeUndoableArrangementEdit = [&h](const juce::String& label, std::function<bool()> mutator) {
        h.undo->executeUndoableArrangementEdit(label, std::move(mutator));
    };
    mc.getMidiClipControllerForTrack = [&h](const TrackId t) { return h.runtime->getMidiClipControllerForTrack(t); };
    mc.noteArrangementSelectionUndo = [&h](ArrangementSelectionUndoSides s) { h.undo->noteArrangementSelectionForCurrentEdit(std::move(s)); };
    mc.refreshAfterEdit = [&h] { h.lanes->syncTracksFromSession(); };
    mc.showMessage = [&messages](const juce::String&, const juce::String& text) { messages.push_back(text); };
    mc.onMidiClipsReplaced = [&h](const TrackId tid, const std::vector<std::uint64_t>& oldIds, const std::uint64_t newId) {
        h.presenter->noteMidiClipsReplaced(tid, oldIds, newId);
    };
    ArrangementMergeCoordinator merge(h.session, *h.lanes, std::move(mc));

    // Scissors, then move the right half apart by a sample offset that is not a whole tick.
    const InstrumentMidiClipId whole = addBeat(h, h.trackA, 0, "Beat");
    h.undo->executeUndoableInstrumentEdit("Split MIDI clip", [&] { return h.ctl(h.trackA).splitInstrumentMidiClip(whole, 48013); });
    InstrumentMidiClipId right = 0;
    for (const auto& c : h.ctl(h.trackA).getClips())
    {
        right = c->id != whole ? c->id : right;
    }
    h.undo->executeUndoableInstrumentEdit("Move MIDI clip", [&] { return h.ctl(h.trackA).shiftInstrumentMidiClipsByDelta({ right }, 30011); });
    h.presenter->openMidiEditorForInstrumentClip(h.trackA, whole);
    pump(30);
    expect(h.roll() != nullptr && MidiEditorProductionFlowAccess::activeClip(*h.roll()) == h.ctl(h.trackA).getClipById(whole),
           "merge + editor: the editor is open on the left half");

    h.lanes->setArrangementEventSelection({ { ArrangementEventKind::MidiClip, h.trackA, whole },
                                            { ArrangementEventKind::MidiClip, h.trackA, right } });
    merge.mergeSelectedEvents();
    pump(30);
    expect(messages.empty() && h.ctl(h.trackA).getClips().size() == 1, "merge + editor: the split, moved halves merge");
    const InstrumentMidiClipId mergedId = h.ctl(h.trackA).getClips().empty() ? 0 : h.ctl(h.trackA).getClips().front()->id;
    expect(h.editorWindow != nullptr && h.editorWindow->isVisible()
               && h.editorWindow->getBoundInstrumentClipId() == std::optional<std::uint64_t>(mergedId) && h.roll() != nullptr
               && MidiEditorProductionFlowAccess::activeClip(*h.roll()) == h.ctl(h.trackA).getClipById(mergedId),
           "merge + editor: the open editor shows the merged event");

    h.undo->invokeUndoFromWindowShortcut();
    pump(30);
    expect(h.ctl(h.trackA).getClips().size() == 2 && h.editorWindow != nullptr
               && h.editorWindow->getBoundInstrumentClipId() == std::optional<std::uint64_t>(whole) && h.roll() != nullptr
               && MidiEditorProductionFlowAccess::activeClip(*h.roll()) == h.ctl(h.trackA).getClipById(whole),
           "merge + editor: undo re-binds the editor to the original half");

    h.undo->invokeRedoFromWindowShortcut();
    pump(30);
    expect(h.ctl(h.trackA).getClips().size() == 1 && h.editorWindow != nullptr
               && h.editorWindow->getBoundInstrumentClipId() == std::optional<std::uint64_t>(mergedId) && h.roll() != nullptr
               && MidiEditorProductionFlowAccess::activeClip(*h.roll()) == h.ctl(h.trackA).getClipById(mergedId),
           "merge + editor: redo re-binds the editor to the merged event");
}
} // namespace

bool isStabilityTestModeActive() noexcept
{
    return false;
}

int main(int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI gui;
    if (argc >= 3 && juce::String(argv[1]) == "--write-placement-fixture")
    {
        // A small project for manual window placement checks: two instrument tracks, one MIDI
        // event each, written through the production save. Plugin fields are cleared afterwards
        // by the caller so DAL loads no real plug-in.
        Harness h;
        (void)addBeat(h, h.trackA, 0, "Beat A");
        (void)addBeat(h, h.trackB, 48000, "Beat B");
        const juce::File file(juce::String::fromUTF8(argv[2]));
        (void)file.getParentDirectory().createDirectory();
        const bool ok = h.session
                            .saveProjectToFile(h.transport, file, kRate, nullptr,
                                               [&h](const TrackId t) { return h.runtime->getMidiClipControllerForTrack(t); })
                            .wasOk();
        std::printf("%s\n", ok ? "fixture written" : "fixture failed");
        return ok ? 0 : 1;
    }
    testCopyPasteToAnotherTrackSingle();
    testCopyPasteToAnotherTrackMulti();
    testPasteInPlaceKeepsSelection();
    testPlacementGroupEditor();
    testInsertSilenceWithEditorOpen();
    testKeepOnTop();
    testMergeWithEditorOpen();
    std::printf("%d checks, %d failure(s)\n", checks, failures);
    return failures == 0 ? 0 : 1;
}

// =============================================================================
// InsertSilenceFocusedTests — "Insert silence" through the production command and UI pieces
// =============================================================================
//
// Real Session, UndoRedoCoordinator (musical callbacks as in the app), InstrumentRuntimeCoordinator,
// instrument + MIDI rows, TimelineRulerView (right-click), InsertSilenceDialog, MainMenuModel and
// the production InsertSilenceCommand. 48 kHz, 120 BPM, 4/4 unless stated: one bar = 96000
// samples, one tick = 25 samples. No audio device.
// =============================================================================

#include "app/InsertSilenceCommand.h"
#include "app/InstrumentMusicalUndoSnapshot.h"
#include "app/InstrumentRuntimeCoordinator.h"
#include "app/InstrumentTimelineRowCoordinator.h"
#include "app/MainMenuModel.h"
#include "app/UndoRedoCoordinator.h"
#include "audio/LatencySettingsStore.h"
#include "diagnostics/StabilityScenarioRunner.h"
#include "domain/AudioClip.h"
#include "domain/InsertSilence.h"
#include "domain/Session.h"
#include "engine/PlaybackEngine.h"
#include "engine/RecorderService.h"
#include "instruments/InstrumentTrackController.h"
#include "io/AudioWaveformCache.h"
#include "io/ProjectFile.h"
#include "plugins/ExperimentalInstrumentHost.h"
#include "plugins/PluginInsertHost.h"
#include "transport/Transport.h"
#include "ui/InsertSilenceDialog.h"
#include "ui/InspectorView.h"
#include "ui/TimelineRulerView.h"
#include "ui/TimelineViewportModel.h"
#include "ui/TrackLanesView.h"
#include "ui/UiPlayheadClock.h"
#include "ui/experimental/ExperimentalMidiPattern.h"

#include <juce_gui_basics/juce_gui_basics.h>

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
    }
    std::printf("[%s] %s\n", ok ? " ok " : "FAIL", what);
}

constexpr double kRate = 48000.0;
constexpr std::int64_t kBar = 96000;
constexpr std::int64_t kTicksPerBar = 3840;
constexpr std::int64_t kSamplesPerTick = 25;

juce::File tempDir()
{
    const juce::File d = juce::File::getSpecialLocation(juce::File::tempDirectory).getChildFile("dal-insert-silence-tests");
    (void)d.createDirectory();
    return d;
}

struct Harness
{
    Session session;
    Transport transport;
    TimelineViewportModel viewport;
    juce::AudioDeviceManager deviceManager;
    RecorderService recorder;
    LatencySettingsStore latencyStore { deviceManager, tempDir().getChildFile("latency.xml") };
    AudioWaveformCache waveformCache;
    PlaybackEngine engine;
    PluginInsertHost plugins;
    UiPlayheadClock clock;
    std::unique_ptr<UndoRedoCoordinator> undo;
    std::unique_ptr<InstrumentRuntimeCoordinator> runtime;
    std::unique_ptr<InspectorView> inspector;
    std::unique_ptr<TrackLanesView> lanes;
    std::unique_ptr<InstrumentTimelineRowCoordinator> rows;
    std::unique_ptr<InsertSilenceCommand> command;
    TrackId instA = kInvalidTrackId;
    TrackId instB = kInvalidTrackId;
    TrackId midiRow = kInvalidTrackId;
    TrackId audioTrack = kInvalidTrackId;
    bool rowsReady = false;
    bool blocked = false;
    int refreshes = 0;
    std::vector<ArrangementEventSelectionRef> selection;

    Harness()
        : engine(transport, session, nullptr, nullptr, nullptr)
    {
        viewport.setSamplesPerPixelIfUnset(400.0);
        session.setArrangementExtentSamples(60 * kBar);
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
        u.buildSortedInstrumentMusicalUndoSnapshot = [this] { return musical(); };
        u.stableSortInstrumentMusicalUndoVector = [](std::vector<ProjectFileExperimentalInstrumentTrackV1>& v) {
            mini_daw_app_transport::stableSortInstrumentMusicalUndoVector(v);
        };
        u.applyInstrumentMusicalUndoVectorToAllKeyedAndStaging
            = [this](const std::vector<ProjectFileExperimentalInstrumentTrackV1>& tracks) {
                  runtime->forEachInstrumentController(
                      [&](TrackId, InstrumentTrackController& ctl) { ctl.applyExperimentalInstrumentMusicalUndoBlock(tracks); });
              };
        undo = std::make_unique<UndoRedoCoordinator>(session, plugins, std::move(u));

        InstrumentTimelineRowCoordinator::Callbacks rc;
        rc.executeUndoableInstrumentEdit = [this](const juce::String& l, std::function<bool()> m) {
            undo->executeUndoableInstrumentEdit(l, std::move(m));
        };
        rows = std::make_unique<InstrumentTimelineRowCoordinator>(session, transport, *lanes, *inspector, viewport,
                                                                  *runtime, std::move(rc));
        rowsReady = true;
        lanes->setArrangementInteractionPeers(rows.get(), runtime.get());

        instA = session.appendExperimentalInstrumentShellTrack("Drums").value_or(kInvalidTrackId);
        instB = session.appendExperimentalInstrumentShellTrack("Keys").value_or(kInvalidTrackId);
        for (const TrackId t : { instA, instB })
        {
            auto* ctl = runtime->getOrCreateInstrumentRuntimeForTrack(t).second;
            expect(ctl != nullptr && ctl->bootstrapGrooveAgentShellForSessionTrack(t), "instrument shell");
            ctl->setTimelineSampleRate(kRate);
        }
        midiRow = session.addMidiTrack().value_or(kInvalidTrackId);
        if (auto* m = runtime->getOrCreateMidiContentControllerForTrack(midiRow))
        {
            m->setTimelineSampleRate(kRate);
        }
        session.addTrack();
        const auto snap = session.loadSessionSnapshotForAudioThread();
        for (int i = 0; i < snap->getNumTracks(); ++i)
        {
            if (trackKindAcceptsTimelineAudioClips(snap->getTrack(i).getKind()))
            {
                audioTrack = snap->getTrack(i).getId();
            }
        }
        lanes->setSize(1400, 640);
        lanes->syncTracksFromSession();
        rows->syncInstrumentTimelineRowAttachmentToSession();

        InsertSilenceCommand::Deps d;
        d.session = &session;
        d.undo = undo.get();
        d.clipControllerForTrack = [this](const TrackId t) { return runtime->getMidiClipControllerForTrack(t); };
        d.isBlocked = [this] { return blocked; };
        d.sampleRate = [] { return kRate; };
        d.seekPlayhead = [this](const std::int64_t s) {
            transport.requestSeek(s);
            clock.reanchorTo(s);
        };
        d.currentSelection = [this] { return selection; };
        d.noteSelectionForUndo = [this](ArrangementSelectionUndoSides s) {
            undo->noteArrangementSelectionForCurrentEdit(std::move(s));
        };
        d.refreshArrangementUi = [this] {
            ++refreshes;
            lanes->syncTracksFromSession();
        };
        command = std::make_unique<InsertSilenceCommand>(std::move(d));
    }

    ~Harness()
    {
        lanes.reset();
        rows.reset();
        runtime.reset();
    }

    std::vector<ProjectFileExperimentalInstrumentTrackV1> musical()
    {
        const auto snap = session.loadSessionSnapshotForAudioThread();
        if (snap == nullptr)
        {
            return {};
        }
        auto v = mini_daw_app_transport::buildSortedInstrumentMusicalUndoSnapshot(
            *snap, mini_daw_app_transport::InstrumentMusicalUndoSnapshotCallbacks {
                       [this](const TrackId t) { return runtime->getMidiClipControllerForTrack(t); } });
        mini_daw_app_transport::stableSortInstrumentMusicalUndoVector(v);
        return v;
    }

    InstrumentTrackController& ctl(const TrackId t) { return *runtime->getMidiClipControllerForTrack(t); }

    std::int64_t playhead()
    {
        return (std::int64_t)std::llround(clock.readDisplaySamples(transport.readPlayheadSamplesForUi(), false, kRate));
    }

    InstrumentMidiClipId putClip(const TrackId t, const std::int64_t start, const std::int64_t length,
                                 std::vector<TimelineMidiNote> notes, std::vector<MidiCcPoint> cc = {})
    {
        InstrumentTrackController& c = ctl(t);
        const InstrumentMidiClipId id = c.createEmptyTimelineMidiClipAtSamples(start);
        InstrumentMidiClip* clip = c.getClipById(id);
        clip->startSamples = start;
        clip->timelineAnchorSamples = start;
        clip->lengthSamples = length;
        clip->pattern.bpm = 120.0;
        clip->pattern.ticksPerQuarter = kDefaultExperimentalTicksPerQuarter;
        clip->pattern.timelineNotes = std::move(notes);
        for (auto& n : clip->pattern.timelineNotes)
        {
            ensureTimelineNoteUid(n);
        }
        clip->pattern.ccPoints = std::move(cc);
        (void)midi_cc::normalizePoints(clip->pattern.ccPoints); // as every editor path keeps them
        c.notifyClipPatternMutated(id);
        return id;
    }
};

TimelineMidiNote note(const int pitch, const std::int64_t startTick, const std::int64_t durTicks, const int velocity = 100)
{
    TimelineMidiNote n;
    n.midiNote = pitch;
    n.startTick = startTick;
    n.durationTicks = durTicks;
    n.velocity = (std::uint8_t)velocity;
    n.offVelocity = 33;
    n.channel = 1;
    return n;
}

MidiCcPoint cc(const int controller, const std::int64_t tick, const int value)
{
    MidiCcPoint p;
    p.controller = (std::uint8_t)controller;
    p.startTick = tick;
    p.value = (std::uint8_t)value;
    p.channel = 1;
    // A pedal is on / off: hold to the next point (other controllers keep the default ramp).
    p.interpolationToNext = controller == 64 ? MidiCcInterpolation::hold : MidiCcInterpolation::linear;
    return p;
}

const PlacedClip* findAudio(const Session& s, const TrackId t, const PlacedClipId id)
{
    const auto snap = s.loadSessionSnapshotForAudioThread();
    for (int i = 0; i < snap->getNumTracks(); ++i)
    {
        const Track& tr = snap->getTrack(i);
        if (tr.getId() != t)
        {
            continue;
        }
        for (int c = 0; c < tr.getNumPlacedClips(); ++c)
        {
            if (tr.getPlacedClip(c).getId() == id)
            {
                return &tr.getPlacedClip(c);
            }
        }
    }
    return nullptr;
}

std::vector<PlacedClip> audioClips(const Session& s, const TrackId t)
{
    const auto snap = s.loadSessionSnapshotForAudioThread();
    for (int i = 0; i < snap->getNumTracks(); ++i)
    {
        if (snap->getTrack(i).getId() == t)
        {
            return snap->getTrack(i).getPlacedClips();
        }
    }
    return {};
}

// --- musical time ---------------------------------------------------------------------------------
void testBarMath()
{
    ProjectMusicalTime mt;
    mt.bpm = 120.0;
    using namespace insert_silence;
    expect(barContainingSample(16 * kBar + 5000, mt, kRate) == 17, "bar math: a click inside bar 17 suggests 17");
    expect(barContainingSample(16 * kBar, mt, kRate) == 17, "bar math: exactly on the one of bar 17 is bar 17 (insert BEFORE it)");
    expect(barContainingSample(16 * kBar - 1, mt, kRate) == 16, "bar math: one sample before is bar 16");
    expect(barContainingSample(0, mt, kRate) == 1, "bar math: project start is bar 1");
    const auto p = makePlan(17, 4, mt, kRate);
    expect(p.has_value() && p->positionSamples == 16 * kBar && p->lengthSamples == 4 * kBar,
           "bar math: 4 bars before 17 = position bar 17, length 4 bars");
    expect(p.has_value() && mapPosition(16 * kBar, *p) == barStartSample(21, mt, kRate),
           "bar math: old bar 17 lands exactly on bar 21");
    // Meter and tempo from the project, no 4/4 assumption, odd rate: bar lines stay exact.
    ProjectMusicalTime odd;
    odd.bpm = 133.0;
    odd.numerator = 7;
    odd.denominator = 8;
    bool exact = true;
    for (int b = 1; b < 3000 && exact; ++b)
    {
        const auto q = makePlan(b, 3, odd, 44100.0);
        exact = q.has_value() && q->lengthSamples > 0
                && mapPosition(barStartSample(b, odd, 44100.0), *q) == barStartSample(b + 3, odd, 44100.0)
                && barContainingSample(barStartSample(b, odd, 44100.0), odd, 44100.0) == b
                && (b == 1 || barContainingSample(barStartSample(b, odd, 44100.0) - 1, odd, 44100.0) == b - 1);
    }
    expect(exact, "bar math: 7/8 at 133 BPM, 44.1 kHz: every bar line maps onto a bar line, rounding consistent");
    PlanError e = PlanError::none;
    expect(!makePlan(0, 1, mt, kRate, &e).has_value() && e == PlanError::barOutOfRange, "bar math: bar 0 is invalid");
    expect(!makePlan(3, 0, mt, kRate, &e).has_value() && e == PlanError::countOutOfRange, "bar math: 0 bars is invalid");
    expect(!makePlan(kMaxBarNumber + 1, 1, mt, kRate).has_value(), "bar math: an absurd bar number is refused");
    expect(InsertSilenceCommand::describe(17, 4) == "Insert 4 bars before bar 17. Existing bar 17 moves to bar 21.",
           "dialog text: what will happen, in ASCII");
}

// --- ruler right-click + Edit menu + dialog --------------------------------------------------------
void testEntryPoints(Harness& h)
{
    TimelineRulerView ruler(h.session, h.transport, h.deviceManager, h.viewport, h.clock);
    ruler.setSize(1200, 40);
    ruler.insertSilenceUnavailableReason = [&h] { return h.command->unavailableReason(); };
    std::optional<std::int64_t> requested;
    ruler.onInsertSilenceRequested = [&](const std::int64_t s) { requested = s; };
    h.viewport.panBySamples(15 * kBar - h.viewport.getVisibleStartSamples(), 1200.0, 60 * kBar);
    // Playhead in bar 5, right-click in bar 17.
    h.transport.requestSeek(4 * kBar + 100);
    h.clock.reanchorTo(4 * kBar + 100);
    const std::int64_t playheadBefore = h.playhead();
    const bool cycleBefore = h.transport.readCycleEnabledForUi();
    const float x = TimelineRulerView::sessionSampleToLocalX(16 * kBar + 30000, 0.f, h.viewport.getVisibleStartSamples(),
                                                             h.viewport.getSamplesPerPixel());
    const juce::MouseInputSource src { juce::Desktop::getInstance().getMainMouseSource() };
    const auto now = juce::Time::getCurrentTime();
    for (const float y : { 10.f, 30.f })
    {
        const juce::Point<float> p { x, y };
        const auto rightMods = juce::ModifierKeys::rightButtonModifier;
        ruler.mouseDown(juce::MouseEvent(src, p, rightMods, 0.f, 0.f, 0.f, 0.f, 0.f, &ruler, &ruler, now, p, now, 1, false));
        ruler.mouseDrag(juce::MouseEvent(src, p.translated(40.f, 0.f), rightMods, 0.f, 0.f, 0.f, 0.f, 0.f, &ruler, &ruler,
                                         now, p, now, 1, true));
        ruler.mouseUp(juce::MouseEvent(src, p, juce::ModifierKeys(), 0.f, 0.f, 0.f, 0.f, 0.f, &ruler, &ruler, now, p, now,
                                       1, false));
        juce::PopupMenu::dismissAllActiveMenus();
    }
    expect(h.playhead() == playheadBefore && h.transport.readCycleEnabledForUi() == cycleBefore,
           "ruler: right-click (upper and lower half, with drag) moves neither the playhead nor cycle");
    const auto sample = ruler.sampleAtLocalX(x);
    expect(sample.has_value() && h.command->barContaining(*sample) == 17,
           "ruler: right-click in bar 17 suggests 17 while the playhead is in bar 5");
    SnapSettings snap;
    snap.enabled = true;
    snap.resolution = SnapResolution::Straight_1_4;
    h.session.setArrangementSnapSettings(snap);
    expect(h.command->barContaining(*sample) == 17, "ruler: snap on does not change the suggested bar");
    snap.enabled = false;
    h.session.setArrangementSnapSettings(snap);
    {
        juce::PopupMenu menu = ruler.buildContextMenu(x);
        juce::PopupMenu::MenuItemIterator it(menu);
        bool found = false;
        while (it.next())
        {
            found = found || (it.getItem().itemID == TimelineRulerView::kInsertSilenceMenuItemId
                              && it.getItem().text == "Insert silence..." && it.getItem().isEnabled);
        }
        expect(found, "ruler: the menu offers an enabled \"Insert silence...\" while stopped");
    }
    h.blocked = true;
    {
        juce::PopupMenu menu = ruler.buildContextMenu(x);
        juce::PopupMenu::MenuItemIterator it(menu);
        bool disabled = false;
        bool reason = false;
        while (it.next())
        {
            disabled = disabled || (it.getItem().itemID == TimelineRulerView::kInsertSilenceMenuItemId && !it.getItem().isEnabled);
            reason = reason || it.getItem().text.contains("transport is stopped");
        }
        expect(disabled && reason, "ruler: while playing / recording the item is disabled with the reason shown");
    }
    h.blocked = false;
    // A plain left-click still seeks (existing gesture kept).
    {
        const juce::Point<float> p { x, 30.f };
        ruler.mouseDown(juce::MouseEvent(src, p, juce::ModifierKeys::leftButtonModifier, 0.f, 0.f, 0.f, 0.f, 0.f, &ruler,
                                         &ruler, now, p, now, 1, false));
        ruler.mouseUp(juce::MouseEvent(src, p, juce::ModifierKeys(), 0.f, 0.f, 0.f, 0.f, 0.f, &ruler, &ruler, now, p, now, 1,
                                       false));
        expect(h.playhead() != playheadBefore, "ruler: a left-click still sets the current time");
    }

    // Edit menu: the item, its enabled state, and dispatch. The app passes the playhead's bar.
    int menuCalls = 0;
    mini_daw_app_menu::MainMenuActions actions;
    actions.insertSilence = [&] { ++menuCalls; };
    actions.insertSilenceUnavailableReason = [&h] { return h.command->unavailableReason(); };
    mini_daw_app_menu::MainMenuModel model(std::move(actions));
    expect(model.getMenuBarNames()[1] == "Edit", "Edit menu: a top-level Edit menu exists");
    bool enabledItem = false;
    {
        juce::PopupMenu m = model.getMenuForIndex(1, "Edit");
        juce::PopupMenu::MenuItemIterator it(m);
        while (it.next())
        {
            enabledItem = enabledItem || (it.getItem().text == "Insert silence..." && it.getItem().isEnabled);
        }
    }
    model.menuItemSelected((int)mini_daw_app_menu::MainMenuCommandId::EditInsertSilence, 1);
    h.transport.requestSeek(4 * kBar + 100);
    h.clock.reanchorTo(4 * kBar + 100);
    expect(enabledItem && menuCalls == 1 && h.command->barContaining(h.playhead()) == 5,
           "Edit menu: Insert silence... is enabled, dispatches, and the playhead's bar (5) is suggested");

    // Dialog: invalid input and Cancel change nothing; Insert passes the values.
    int inserts = 0;
    int closes = 0;
    std::optional<int> previewBar;
    InsertSilenceDialog::Callbacks cb;
    cb.describe = [](const int b, const int c) { return InsertSilenceCommand::describe(b, c); };
    cb.previewChanged = [&](const std::optional<int> b, int) { previewBar = b; };
    cb.insert = [&](int, int) {
        ++inserts;
        return true;
    };
    cb.closed = [&] { ++closes; };
    {
        InsertSilenceDialog dlg(17, cb);
        expect(dlg.beforeBar() == std::optional<int>(17) && dlg.barCount() == std::optional<int>(1) && dlg.insertEnabled()
                   && previewBar == std::optional<int>(17),
               "dialog: suggested bar, 1 bar by default, preview marker requested");
        dlg.barCountEditor().setText("4", juce::dontSendNotification);
        dlg.refresh();
        expect(dlg.summaryText() == "Insert 4 bars before bar 17. Existing bar 17 moves to bar 21.", "dialog: summary updates");
        dlg.beforeBarEditor().setText("0", juce::dontSendNotification);
        dlg.refresh();
        dlg.pressInsert();
        expect(!dlg.insertEnabled() && inserts == 0 && !previewBar.has_value(), "dialog: bar 0 is invalid, Insert does nothing");
        dlg.beforeBarEditor().setText("", juce::dontSendNotification);
        dlg.refresh();
        dlg.pressInsert();
        expect(inserts == 0, "dialog: empty input does nothing");
        dlg.pressCancel();
        expect(inserts == 0 && closes == 1, "dialog: Cancel closes without inserting");
    }
    expect(closes == 1, "dialog: closing reports once");
}

// --- the operation --------------------------------------------------------------------------------
struct State
{
    std::vector<std::vector<PlacedClip>> audio;
    std::vector<ProjectFileExperimentalInstrumentTrackV1> musical;
    std::int64_t left = 0;
    std::int64_t right = 0;
    std::int64_t extent = 0;
};

State capture(Harness& h)
{
    State s;
    const auto snap = h.session.loadSessionSnapshotForAudioThread();
    for (int i = 0; i < snap->getNumTracks(); ++i)
    {
        s.audio.push_back(snap->getTrack(i).getPlacedClips());
    }
    s.musical = h.musical();
    s.left = snap->getLeftLocatorSamples();
    s.right = snap->getRightLocatorSamples();
    s.extent = h.session.getArrangementExtentSamples();
    return s;
}

bool sameAudio(const std::vector<std::vector<PlacedClip>>& a, const std::vector<std::vector<PlacedClip>>& b)
{
    if (a.size() != b.size())
    {
        return false;
    }
    for (size_t t = 0; t < a.size(); ++t)
    {
        if (a[t].size() != b[t].size())
        {
            return false;
        }
        for (size_t i = 0; i < a[t].size(); ++i)
        {
            const PlacedClip& x = a[t][i];
            const PlacedClip& y = b[t][i];
            if (x.getId() != y.getId() || x.getStartSample() != y.getStartSample()
                || x.getLeftTrimSamples() != y.getLeftTrimSamples()
                || x.getEffectiveLengthSamples() != y.getEffectiveLengthSamples() || x.getEventGainDb() != y.getEventGainDb()
                || x.getFadeInSamples() != y.getFadeInSamples() || x.getFadeOutSamples() != y.getFadeOutSamples())
            {
                return false;
            }
        }
    }
    return true;
}

void dumpMusical(const char* tag, const std::vector<ProjectFileExperimentalInstrumentTrackV1>& v)
{
    for (const auto& row : v)
    {
        std::printf("       %s row %llu clips=%d enabled=%d power=%d muted=%d kind=%s\n", tag, (unsigned long long)row.trackId,
                    (int)row.clips.size(), (int)row.enabled, (int)row.powerOn, (int)row.muted,
                    row.instrumentKind.toRawUTF8());
        for (const auto& c : row.clips)
        {
            std::printf("         id=%llu start=%lld anchor=%lld len=%lld notes=%d cc=%d roll=%lld spp=%.3f\n",
                        (unsigned long long)c.id, (long long)c.startSamples,
                        (long long)c.timelineAnchorSamples.value_or(-1), (long long)c.lengthSamples,
                        (int)c.timelineNotes.size(), (int)c.ccPoints.size(), (long long)c.midiRollVisibleStartSamples,
                        c.midiRollSamplesPerPixel);
        }
    }
}

void firstMusicalDiff(const std::vector<ProjectFileExperimentalInstrumentTrackV1>& a,
                      const std::vector<ProjectFileExperimentalInstrumentTrackV1>& b)
{
    for (size_t r = 0; r < a.size() && r < b.size(); ++r)
    {
        const auto& x = a[r];
        const auto& y = b[r];
        if (x.name != y.name)
        {
            std::printf("       diff row %d name\n", (int)r);
        }
        for (size_t c = 0; c < x.clips.size() && c < y.clips.size(); ++c)
        {
            const auto& p = x.clips[c];
            const auto& q = y.clips[c];
            if (p.laneStartFractionPermille != q.laneStartFractionPermille || p.laneEndFractionPermille != q.laneEndFractionPermille)
            {
                std::printf("       diff row %d clip %d lane fractions %d/%d vs %d/%d\n", (int)r, (int)c, p.laneStartFractionPermille,
                            p.laneEndFractionPermille, q.laneStartFractionPermille, q.laneEndFractionPermille);
            }
            if (p.ticksPerQuarter != q.ticksPerQuarter)
            {
                std::printf("       diff row %d clip %d tpq\n", (int)r, (int)c);
            }
            for (size_t n = 0; n < p.timelineNotes.size() && n < q.timelineNotes.size(); ++n)
            {
                const auto& u = p.timelineNotes[n];
                const auto& v = q.timelineNotes[n];
                if (u.midiNote != v.midiNote || u.velocity != v.velocity || u.offVelocity != v.offVelocity
                    || u.channel != v.channel || u.startTick != v.startTick || u.durationTicks != v.durationTicks)
                {
                    std::printf("       diff row %d clip %d note %d: %d/%lld/%lld vs %d/%lld/%lld\n", (int)r, (int)c, (int)n,
                                (int)u.midiNote, (long long)u.startTick, (long long)u.durationTicks, (int)v.midiNote,
                                (long long)v.startTick, (long long)v.durationTicks);
                }
            }
            for (size_t n = 0; n < p.ccPoints.size() && n < q.ccPoints.size(); ++n)
            {
                const auto& u = p.ccPoints[n];
                const auto& v = q.ccPoints[n];
                if (u.startTick != v.startTick || u.controller != v.controller || u.value != v.value || u.channel != v.channel
                    || u.interpolationToNext != v.interpolationToNext)
                {
                    std::printf("       diff row %d clip %d cc %d: c%d t%lld v%d i%d vs c%d t%lld v%d i%d\n", (int)r, (int)c, (int)n,
                                (int)u.controller, (long long)u.startTick, (int)u.value, (int)u.interpolationToNext,
                                (int)v.controller, (long long)v.startTick, (int)v.value, (int)v.interpolationToNext);
                }
            }
        }
    }
}

bool sameState(const State& a, const State& b)
{
    const bool audio = sameAudio(a.audio, b.audio);
    const bool musical = experimentalInstrumentTracksMusicalUndoEqual(a.musical, b.musical);
    const bool locators = a.left == b.left && a.right == b.right;
    const bool extent = a.extent == b.extent;
    if (!(audio && musical && locators && extent))
    {
        if (!musical)
        {
            dumpMusical("A", a.musical);
            dumpMusical("B", b.musical);
            firstMusicalDiff(a.musical, b.musical);
        }
        std::printf("       differs: audio=%d musical=%d locators=%d (%lld,%lld vs %lld,%lld) extent=%d (%lld vs %lld)\n",
                    (int)!audio, (int)!musical, (int)!locators, (long long)a.left, (long long)a.right, (long long)b.left,
                    (long long)b.right, (int)!extent, (long long)a.extent, (long long)b.extent);
    }
    return audio && musical && locators && extent;
}

bool runtimeHostLoaded(Harness& h, const TrackId t)
{
    ExperimentalInstrumentHost* host = h.runtime->getInstrumentHostForTrack(t);
    return host != nullptr && host->hasInstrument();
}

void testOperation(Harness& h)
{
    // ---- set up: audio, two instrument rows, one MIDI row; Off and muted rows -------------------
    juce::AudioBuffer<float> ramp(2, 2000000);
    for (int ch = 0; ch < 2; ++ch)
    {
        for (int i = 0; i < ramp.getNumSamples(); ++i)
        {
            ramp.setSample(ch, i, (float)i / 2000000.0f);
        }
    }
    const auto material = std::make_shared<const AudioClip>(std::move(ramp), kRate, tempDir().getChildFile("Audio/ramp.wav").getFullPathName());
    const std::int64_t P = 16 * kBar; // bar 17
    const std::int64_t L = 4 * kBar;
    expect(h.session.addPlacedClipFromExistingMaterial(material, 10 * kBar, 0, 6 * kBar, h.audioTrack).wasOk(),
           "audio: event ending exactly at P");
    expect(h.session.addPlacedClipFromExistingMaterial(material, 14 * kBar, 1000, 4 * kBar, h.audioTrack).wasOk(),
           "audio: event across P (left trim 1000)");
    expect(h.session.addPlacedClipFromExistingMaterial(material, P, 0, kBar, h.audioTrack).wasOk(),
           "audio: event starting exactly at P");
    const std::vector<PlacedClip> audioBefore = audioClips(h.session, h.audioTrack);
    PlacedClipId endsAtP = 0;
    PlacedClipId across = 0;
    PlacedClipId startsAtP = 0;
    for (const PlacedClip& c : audioBefore)
    {
        if (c.getStartSample() == 10 * kBar)
        {
            endsAtP = c.getId();
        }
        else if (c.getStartSample() == 14 * kBar)
        {
            across = c.getId();
        }
        else if (c.getStartSample() == P)
        {
            startsAtP = c.getId();
        }
    }
    h.session.setClipEventAmplitude(across, -6.0f, 3000, 5000);
    h.session.setTrackOff(h.audioTrack, true);
    h.session.setTrackMuted(h.audioTrack, true);

    // MIDI on instrument A (start bar 15, 4 bars): before P, across P, exactly at P; sustain held
    // across P and released after; CC7 changing after P.
    const std::int64_t S = 14 * kBar;
    const std::int64_t crossOnTick = 2 * kTicksPerBar - 1920; // two quarters before P
    const InstrumentMidiClipId clipA = h.putClip(
        h.instA, S, 4 * kBar,
        { note(36, 0, 960), note(40, crossOnTick, kTicksPerBar, 90), note(44, 2 * kTicksPerBar, 480) },
        { cc(64, crossOnTick, 127), cc(64, 2 * kTicksPerBar + 1320, 0), cc(7, 0, 100), cc(7, 2 * kTicksPerBar + 1320, 50) });
    // A clip entirely before P with a note hidden after its window end.
    const InstrumentMidiClipId earlyA = h.putClip(h.instA, 2 * kBar, kBar, { note(50, 0, 480), note(51, kTicksPerBar + 960, 480) });
    // Instrument B is Off; its clip lies after P. The MIDI row has a clip across P.
    const InstrumentMidiClipId clipB = h.putClip(h.instB, 30 * kBar, kBar, { note(60, 0, 960) });
    h.session.setTrackOff(h.instB, true);
    const InstrumentMidiClipId clipM = h.putClip(h.midiRow, 15 * kBar, 2 * kBar, { note(62, 1920, kTicksPerBar) });
    const InstrumentMidiClip* clipAPtrBefore = h.ctl(h.instA).getClipById(clipA);

    h.session.setLeftLocatorAtSample(10 * kBar);
    h.session.setRightLocatorAtSample(18 * kBar);
    h.selection = { { ArrangementEventSelectionKind::AudioClip, h.audioTrack, across } };
    const State before = capture(h);
    const int undoBefore = h.undo->undoStackSizeForDiagnostics();
    const bool bWasLoaded = runtimeHostLoaded(h, h.instB);

    // ---- refused while blocked, and invalid input: nothing changes -----------------------------
    h.blocked = true;
    expect(h.command->run(17, 4) == InsertSilenceCommand::Result::blocked && sameState(capture(h), before)
               && h.undo->undoStackSizeForDiagnostics() == undoBefore,
           "blocked: refused while playing / recording, nothing changes");
    h.blocked = false;
    expect(h.command->run(0, 4) == InsertSilenceCommand::Result::invalidInput && sameState(capture(h), before)
               && h.undo->undoStackSizeForDiagnostics() == undoBefore,
           "invalid: bar 0 changes nothing (no undo step)");

    // ---- insert 4 bars before bar 17 -----------------------------------------------------------
    h.transport.requestSeek(4 * kBar);
    h.clock.reanchorTo(4 * kBar);
    const auto result = h.command->run(17, 4);
    expect(result == InsertSilenceCommand::Result::inserted && h.undo->undoStackSizeForDiagnostics() == undoBefore + 1,
           "insert: one undo step");
    expect(h.playhead() == P, "insert: the playhead goes to the insert position");
    const State after = capture(h);

    // Audio.
    const std::vector<PlacedClip> a = audioClips(h.session, h.audioTrack);
    const PlacedClip* e = findAudio(h.session, h.audioTrack, endsAtP);
    const PlacedClip* l = findAudio(h.session, h.audioTrack, across);
    const PlacedClip* s = findAudio(h.session, h.audioTrack, startsAtP);
    const PlacedClip* r = nullptr;
    for (const PlacedClip& c : a)
    {
        if (c.getId() != endsAtP && c.getId() != across && c.getId() != startsAtP)
        {
            r = findAudio(h.session, h.audioTrack, c.getId());
        }
    }
    expect(a.size() == 4 && e != nullptr && e->getStartSample() == 10 * kBar && e->getEffectiveLengthSamples() == 6 * kBar,
           "audio: an event ending exactly at P is untouched (Off + muted row)");
    expect(s != nullptr && s->getStartSample() == P + L && s->getLeftTrimSamples() == 0, "audio: an event starting at P moves by L");
    expect(l != nullptr && r != nullptr && l->getStartSample() == S && l->getEffectiveLengthSamples() == 2 * kBar
               && l->getLeftTrimSamples() == 1000,
           "audio: across P: the left part keeps id, start and trim");
    expect(r != nullptr && r->getStartSample() == P + L && r->getEffectiveLengthSamples() == 2 * kBar
               && r->getLeftTrimSamples() == 1000 + 2 * kBar && r->getMaterial() == l->getMaterial(),
           "audio: across P: the right part continues with the next source sample after the gap (no render)");
    expect(l != nullptr && r != nullptr && l->getEventGainDb() == -6.0f && r->getEventGainDb() == -6.0f
               && l->getFadeInSamples() == 3000 && l->getFadeOutSamples() == 0 && r->getFadeInSamples() == 0
               && r->getFadeOutSamples() == 5000,
           "audio: gain copied; fade-in stays left, fade-out right, no new fades");
    {
        int li = -1;
        int ri = -1;
        for (int i = 0; i < (int)a.size(); ++i)
        {
            li = a[(size_t)i].getId() == across ? i : li;
            ri = (r != nullptr && a[(size_t)i].getId() == r->getId()) ? i : ri;
        }
        expect(li >= 0 && ri == li + 1, "audio: the right part sits right after the left part in the layer order");
    }

    // MIDI on instrument A.
    InstrumentTrackController& ca = h.ctl(h.instA);
    const InstrumentMidiClip* left = ca.getClipById(clipA);
    const InstrumentMidiClip* right = nullptr;
    for (const auto& c : ca.getClips())
    {
        if (c->id != clipA && c->id != earlyA)
        {
            right = c.get();
        }
    }
    expect(left == clipAPtrBefore, "MIDI: the left part is the same clip object (open editors keep their pointer)");
    expect(left != nullptr && left->startSamples == S && left->lengthSamples == 2 * kBar && left->timelineAnchorSamples == S,
           "MIDI: left part keeps id, start and anchor; window ends at P");
    expect(right != nullptr && right->startSamples == P + L && right->lengthSamples == 2 * kBar
               && right->timelineAnchorSamples == S + L,
           "MIDI: right part starts at P + L, anchor moved by L (ticks unchanged)");
    bool leftNotesOk = false;
    bool rightNotesOk = false;
    if (left != nullptr && right != nullptr)
    {
        const auto& ln = left->pattern.timelineNotes;
        const auto& rn = right->pattern.timelineNotes;
        leftNotesOk = ln.size() == 2 && ln[0].midiNote == 36 && ln[1].midiNote == 40
                      && ln[1].startTick + ln[1].durationTicks == 2 * kTicksPerBar;
        bool tail = false;
        bool atP = false;
        for (const auto& n : rn)
        {
            tail = tail
                   || (n.midiNote == 40 && n.startTick == 2 * kTicksPerBar
                       && n.startTick + n.durationTicks == crossOnTick + kTicksPerBar && n.velocity == 90 && n.offVelocity == 33
                       && n.channel == 1);
            atP = atP || (n.midiNote == 44 && n.startTick == 2 * kTicksPerBar);
        }
        rightNotesOk = rn.size() == 2 && tail && atP;
    }
    expect(leftNotesOk, "MIDI: the note across P ends at P in the left part");
    expect(rightNotesOk, "MIDI: it resumes at P + L with the remaining length, same pitch / velocity / channel");
    const InstrumentMidiClip* early = ca.getClipById(earlyA);
    expect(early != nullptr && early->startSamples == 2 * kBar && early->lengthSamples == kBar
               && early->pattern.timelineNotes.size() == 2,
           "MIDI: a clip before P is untouched (its hidden note stays hidden)");

    // What the engine will play: the render snapshot of instrument A.
    const auto rs = ca.loadRenderSnapshotForAudioThread();
    bool resumedOn = false;
    bool headOffAtP = false;
    bool nothingInGap = true;
    for (const auto& n : rs->notes)
    {
        resumedOn = resumedOn || (n.midiNote == 40 && n.absSample == P + L
                                  && n.noteOffAbsSample == S + L + (crossOnTick + kTicksPerBar) * kSamplesPerTick);
        headOffAtP = headOffAtP || (n.midiNote == 40 && n.absSample == S + crossOnTick * kSamplesPerTick && n.noteOffAbsSample == P);
        nothingInGap = nothingInGap && !(n.absSample >= P && n.absSample < P + L);
    }
    expect(headOffAtP, "render: the sounding note stops at P");
    expect(resumedOn, "render: a new note-on at P + L with the remaining length");
    expect(nothingInGap, "render: no note starts inside the inserted bars");
    bool pedalUpAtP = false;
    bool pedalRestated = false;
    bool ccInGap = false;
    for (const auto& st : rs->ccStreams)
    {
        for (const auto& ev : st.events)
        {
            pedalUpAtP = pedalUpAtP || (st.controller == 64 && ev.absSample == P && ev.value == 0);
            pedalRestated = pedalRestated || (st.controller == 64 && ev.absSample == P + L && ev.value == 127);
            ccInGap = ccInGap || (ev.absSample > P && ev.absSample < P + L);
        }
    }
    expect(pedalUpAtP, "render: a held sustain pedal is released at P (no note held through the gap)");
    expect(pedalRestated, "render: the controller state (sustain) is restated before the moved material");
    expect(!ccInGap, "render: no controller event inside the inserted bars");

    // Other rows: Off instrument B (no plug-in load), MIDI row.
    const InstrumentMidiClip* b = h.ctl(h.instB).getClipById(clipB);
    expect(b != nullptr && b->startSamples == 30 * kBar + L && b->timelineAnchorSamples == 30 * kBar + L,
           "Off instrument row: its clip moves too");
    expect(runtimeHostLoaded(h, h.instB) == bWasLoaded, "Off instrument row: no plug-in was loaded");
    const InstrumentMidiClip* m = h.ctl(h.midiRow).getClipById(clipM);
    expect(m != nullptr && m->startSamples == 15 * kBar && m->lengthSamples == kBar, "MIDI row: its clip is split at P too");

    // Locators, extent, selection.
    expect(after.left == 10 * kBar && after.right == 18 * kBar + L, "locators: L before P stays, R after P moves (range stretched)");
    expect(after.extent == before.extent + L, "extent: grows by the inserted length");

    // ---- undo / redo -------------------------------------------------------------------------
    h.undo->invokeUndoFromWindowShortcut();
    expect(sameState(capture(h), before), "undo: audio, MIDI, locators and extent are back exactly");
    expect(ca.getClipById(clipA) != nullptr && ca.getClips().size() == 2, "undo: the original MIDI clips are back");
    h.undo->invokeRedoFromWindowShortcut();
    expect(sameState(capture(h), after), "redo: the same result again");
    h.undo->invokeUndoFromWindowShortcut();
    expect(sameState(capture(h), before), "undo after redo: back again");
    h.undo->invokeRedoFromWindowShortcut();

    // ---- save / reopen data --------------------------------------------------------------------
    const juce::File file = tempDir().getChildFile("insert-silence.dalproj");
    (void)tempDir().getChildFile("Audio").createDirectory();
    (void)tempDir().getChildFile("Audio/ramp.wav").replaceWithText("placeholder");
    const juce::Result saveResult = h.session.saveProjectToFile(
        h.transport, file, kRate, nullptr, [&h](const TrackId t) { return h.runtime->getMidiClipControllerForTrack(t); });
    const bool saved = saveResult.wasOk();
    if (!saved)
    {
        std::printf("       save: %s\n", saveResult.getErrorMessage().toRawUTF8());
    }
    ProjectFileV1 read;
    const bool readOk = saved && readProjectFile(file, read).wasOk();
    bool audioInFile = false;
    bool midiInFile = false;
    if (readOk)
    {
        for (const auto& t : read.tracks)
        {
            for (const auto& c : t.clips)
            {
                audioInFile = audioInFile || (c.startSample == P + L && c.leftTrimSamples == 1000 + 2 * kBar);
            }
        }
        for (const auto& row : read.experimentalInstrumentTracks)
        {
            for (const auto& c : row.clips)
            {
                midiInFile = midiInFile || (c.startSamples == P + L && c.timelineAnchorSamples == S + L);
            }
        }
    }
    expect(audioInFile && midiInFile, "save: the moved / split events are written as shown");
}

// Insertion at the very start: everything moves.
void testAtProjectStart(Harness& h)
{
    const auto before = audioClips(h.session, h.audioTrack);
    std::vector<std::int64_t> starts;
    for (const auto& c : before)
    {
        starts.push_back(c.getStartSample());
    }
    expect(h.command->run(1, 2) == InsertSilenceCommand::Result::inserted, "start: insert 2 bars before bar 1");
    const auto after = audioClips(h.session, h.audioTrack);
    bool allMoved = after.size() == before.size();
    for (size_t i = 0; allMoved && i < after.size(); ++i)
    {
        allMoved = after[i].getStartSample() == starts[i] + 2 * kBar;
    }
    expect(allMoved, "start: every event moves by 2 bars, nothing is split");
    expect(h.playhead() == 0, "start: the playhead goes to the project start");
}
} // namespace

bool isStabilityTestModeActive() noexcept
{
    return false;
}

int main()
{
    juce::ScopedJuceInitialiser_GUI gui;
    testBarMath();
    Harness h;
    testEntryPoints(h);
    testOperation(h);
    testAtProjectStart(h);
    std::printf("\n%d checks, %d failure(s)\n", checks, failures);
    return failures == 0 ? 0 : 1;
}

#include "ExperimentalMidiEditorWindow.h"
#include "ui/WindowScreenFit.h"
#include "io/InstrumentMidiClipExport.h"
#include "ExperimentalMidiPattern.h"
#include "ExperimentalMidiPatternPlayer.h"
#include "ExperimentalPianoRollView.h"
#include "MidiEditorTitleStatus.h"
#include "MidiEditorToolbarLayout.h"
#include "instruments/InstrumentTrackController.h"
#include "plugins/ExperimentalInstrumentHost.h"

#include "domain/Session.h"
#include "transport/Transport.h"
#include "ui/SnapSettings.h"
#include "ui/SnapResolutionComboBox.h"
#include "ui/TimelineViewportModel.h"
#include "ui/TransportShortcutKeys.h"
#include "ui/CollapsibleSideStrip.h"
#include "ui/TrackStripButtonGlyphs.h"
#include "ui/WindowOwnership.h"
#include "diagnostics/UndoDiagnosticConfig.h"
#include "diagnostics/UndoDiagnosticFileLog.h"
#include "diagnostics/DrumNameDiagnosticConfig.h"

#include <juce_audio_devices/juce_audio_devices.h>

#include <algorithm>
#include <cmath>
#include <optional>
#include <utility>

namespace
{
    constexpr int kInitialEditorWidth = 1100;
    constexpr int kInitialEditorHeight = 760;

    [[nodiscard]] juce::String ptrToLog(const void* p) noexcept
    {
        return p != nullptr ? juce::String::formatted("%p", p) : juce::String("null");
    }

    void applyPianoRollPitchRangeForInstrument(ExperimentalPianoRollView& roll,
                                               const InstrumentTrackController* track) noexcept
    {
        // Phase B.1: all row modes and all instruments expose the full MIDI range 0–127
        // (C-2 … G8). Piano/Drum are display modes, not different legal pitch ranges; the old
        // per-instrument-kind spans (drums 24–72, melodic 12–108) hid VB3-II's upper notes.
        juce::ignoreUnused(track);
        roll.setEditablePitchRange(ExperimentalPianoRollView::kFullPitchLow,
                                   ExperimentalPianoRollView::kFullPitchHigh);
    }

    /// "Keep on top" pin: a toggle in DAL's strip-button style with a drawn pushpin (no text glyph).
    /// Lit (accent face, pin upright) when on; neutral face, pin tilted when off. Never takes
    /// keyboard focus, so a click cannot steal keys from the roll or the arrangement.
    class KeepOnTopPinButton final : public juce::Button
    {
    public:
        KeepOnTopPinButton()
            : juce::Button("Keep on top")
        {
            setClickingTogglesState(true);
            setTooltip("Keep on top");
            setWantsKeyboardFocus(false);
            setMouseClickGrabsKeyboardFocus(false);
        }

        void paintButton(juce::Graphics& g, const bool highlighted, const bool down) override
        {
            using namespace track_strip_glyphs;
            const bool on = getToggleState();
            const auto body = getLocalBounds().toFloat().reduced(1.0f);
            const float side = juce::jmin(body.getWidth(), body.getHeight());
            const auto square = body.withSizeKeepingCentre(side, side);
            drawStandardStripButtonFace(g, square, juce::Colour(on ? 0xff2f6f9fu : kNeutralFaceArgb),
                                        juce::Colour(kCtlNeutralEdgeArgb), highlighted || down);
            // Pushpin: round head, collar, needle; upright when on, tilted when off.
            const float s = side;
            juce::Path pin;
            pin.addEllipse(-0.20f * s, -0.36f * s, 0.40f * s, 0.24f * s);          // head
            pin.addRectangle(-0.07f * s, -0.14f * s, 0.14f * s, 0.14f * s);         // collar
            pin.addRectangle(-0.22f * s, 0.0f, 0.44f * s, 0.06f * s);               // flange
            pin.addTriangle(-0.035f * s, 0.06f * s, 0.035f * s, 0.06f * s, 0.0f, 0.36f * s); // needle
            const auto centre = square.getCentre();
            pin.applyTransform(juce::AffineTransform::rotation(on ? 0.0f : 0.6f).translated(centre.x, centre.y));
            g.setColour(juce::Colour(on ? 0xfff8f8ffu : kGlyphOffLetterArgb));
            g.fillPath(pin);
        }
    };
} // namespace

class ExperimentalMidiEditorWindow::Body final : public juce::Component,
                                                 public collapsible_side_strip::Host,
                                                 private juce::Timer,
                                                 private juce::ChangeListener
{
    friend class ExperimentalMidiEditorWindow;

public:
    explicit Body(ExperimentalInstrumentHost& hostIn)
        : host_(hostIn)
        , player_(std::make_unique<ExperimentalMidiPatternPlayer>(hostIn))
        , midiRollResizeSplitter_(*this)
        , midiRollCollapsedKnob_(*this)
    {
        addAndMakeVisible(viewport_);
        viewport_.setScrollBarsShown(false, true);
        addAndMakeVisible(midiRollResizeSplitter_);
        midiRollResizeSplitter_.setVisible(false);
        addAndMakeVisible(midiRollCollapsedKnob_);
        midiRollCollapsedKnob_.setVisible(false);

        // Selected-note MIDI byte fields (Cubase-style compact info): note-on velocity + note-off
        // (release) velocity for the current selection. Placed before the tool buttons.
        configureSelectedNoteField(selectedNoteVelLabel_,
                                   selectedNoteVelField_,
                                   "Vel",
                                   "Note-on velocity.",
                                   /*offField=*/false);
        configureSelectedNoteField(selectedNoteOffLabel_,
                                   selectedNoteOffField_,
                                   "Off",
                                   "Note-off velocity; many instruments ignore this.",
                                   /*offField=*/true);
        configureSelectedNoteLengthField();

        addAndMakeVisible(transportPlayButton_);
        transportPlayButton_.setButtonText("Play");
        transportPlayButton_.onClick = [this] {
            if (transportCommands_.onTogglePlayPause)
            {
                transportCommands_.onTogglePlayPause();
            }
        };

        addAndMakeVisible(transportStopButton_);
        transportStopButton_.setButtonText("Stop");
        transportStopButton_.onClick = [this] {
            if (transportCommands_.onStop)
            {
                transportCommands_.onStop();
            }
        };

        // No Cycle toolbar button: the blue cycle-range field in the roll's ruler is the
        // authoritative editor interaction for toggling Cycle (clicking it toggles; its
        // enabled/disabled visual state and the loop playback behavior are unchanged).

        addAndMakeVisible(recordButton_);
        recordButton_.setButtonText("Record");
        recordButton_.setTooltip("Record armed audio track (same as main window; uses numpad * or * key).");
        recordButton_.onClick = [this] {
            if (transportCommands_.onToggleRecord)
            {
                transportCommands_.onToggleRecord();
            }
        };
        recordButton_.setEnabled(false);

        transportPlayButton_.setEnabled(false);
        transportStopButton_.setEnabled(false);

        addAndMakeVisible(exportButton_);
        exportButton_.setButtonText("Export MIDI...");
        exportButton_.onClick = [this] { beginExportMidi(); };

        addAndMakeVisible(arrangementSnapToggle_);
        arrangementSnapToggle_.setClickingTogglesState(true);
        arrangementSnapToggle_.setTooltip("Snap");
        arrangementSnapToggle_.setButtonText("Snap");
        arrangementSnapToggle_.onClick = [this] { handleArrangementSnapControlsChangedByUser(); };

        addAndMakeVisible(arrangementSnapResolutionCombo_);
        clearAndPopulateSnapResolutionComboBox(arrangementSnapResolutionCombo_);
        arrangementSnapResolutionCombo_.setTooltip("Snap resolution");
        arrangementSnapResolutionCombo_.onChange = [this] { handleArrangementSnapControlsChangedByUser(); };

        addAndMakeVisible(displayLabel_);
        displayLabel_.setText("Display", juce::dontSendNotification);
        displayLabel_.setJustificationType(juce::Justification::centredRight);
        displayLabel_.setColour(juce::Label::textColourId, juce::Colours::lightgrey);

        addAndMakeVisible(displayBox_);
        displayBox_.addItem("Hits", 1);
        displayBox_.addItem("Bars", 2);
        // Default to Bars so drum and melodic editors behave identically: every note is the same
        // stretchable TimelineMidiNote (drum sounds ignore the duration; the length is a visual aid).
        displayBox_.setSelectedId(2, juce::dontSendNotification);
        displayBox_.onChange = [this] { pushDisplayToRoll(); };

        addAndMakeVisible(rowsLabel_);
        rowsLabel_.setText("Rows", juce::dontSendNotification);
        rowsLabel_.setJustificationType(juce::Justification::centredRight);
        rowsLabel_.setColour(juce::Label::textColourId, juce::Colours::lightgrey);

        addAndMakeVisible(rowsBox_);
        rowsBox_.addItem("Piano", 1);
        rowsBox_.addItem("Drum Names", 2);
        rowsBox_.setSelectedId(1, juce::dontSendNotification);
        // `onChange` only fires for user selections (programmatic changes use dontSendNotification),
        // so a manual pick pins the mode until the editor binds to a different track.
        rowsBox_.onChange = [this] {
            userRowsModeOverride_ = true;
            pushRowsModeToRoll();
        };

        addAndMakeVisible(timelineRulerFormatCombo_);
        timelineRulerFormatCombo_.clear(juce::dontSendNotification);
        timelineRulerFormatCombo_.addItem("Bars + Beats", Session::kTimelineRulerFormatComboIdBarsBeats);
        timelineRulerFormatCombo_.addItem("Seconds", Session::kTimelineRulerFormatComboIdSeconds);
        timelineRulerFormatCombo_.setTooltip("Timeline ruler time format (shared with the main arrangement).");
        timelineRulerFormatCombo_.onChange = [this] {
            if (sessionForRoll_ == nullptr)
            {
                return;
            }
            const int id = timelineRulerFormatCombo_.getSelectedId();
            if (id == Session::kTimelineRulerFormatComboIdBarsBeats)
            {
                sessionForRoll_->setTimelineRulerTimeDisplay(Session::TimelineRulerTimeDisplay::MusicalBarsBeats);
            }
            else if (id == Session::kTimelineRulerFormatComboIdSeconds)
            {
                sessionForRoll_->setTimelineRulerTimeDisplay(Session::TimelineRulerTimeDisplay::TimeSeconds);
            }
        };

        addAndMakeVisible(followPlayheadToggle_);
        followPlayheadToggle_.setButtonText("Follow");
        followPlayheadToggle_.setClickingTogglesState(true);
        followPlayheadToggle_.onClick = [this] {
            if (auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
            {
                rv->setFollowPlayheadEnabled(followPlayheadToggle_.getToggleState());
            }
        };

        addAndMakeVisible(keepOnTopButton_);

        addAndMakeVisible(fitDrumsButton_);
        fitDrumsButton_.setButtonText("Fit Drums");
        fitDrumsButton_.onClick = [this] { applyFitDrums(); };
        updateFitDrumsButtonState();

        // Channel diagnostics: a read-only readout of what the selected notes *store* versus what the
        // track *sends*, plus the two explicit commands that bake the track channel into the notes.
        addAndMakeVisible(midiChannelReadoutLabel_);
        midiChannelReadoutLabel_.setFont(juce::FontOptions(11.0f));
        midiChannelReadoutLabel_.setJustificationType(juce::Justification::centredLeft);
        midiChannelReadoutLabel_.setColour(juce::Label::textColourId, juce::Colour(0xffa8b4c8));

        addAndMakeVisible(midiChannelMenuButton_);
        midiChannelMenuButton_.setButtonText("Remap");
        midiChannelMenuButton_.setTooltip(
            "Remap note MIDI channels to the track's fixed channel (selected or all notes).");
        midiChannelMenuButton_.onClick = [this] { showMidiChannelMenu(); };

        addAndMakeVisible(modeLabel_);
        modeLabel_.setFont(juce::FontOptions(11.0f));
        modeLabel_.setJustificationType(juce::Justification::centredLeft);
        modeLabel_.setColour(juce::Label::textColourId, juce::Colour(0xffc8c8d8));

        rebuildRollViewOnly();

        ExperimentalMidiPatternPlayer::writeMidiEditorLogLine(
            "midi-editor: window opened bpm=" + juce::String(pattern_.bpm, 2));

        ExperimentalMidiPatternPlayer::writeMidiEditorLogLine(
            juce::String("midi-editor: opened hasInstrument=") + (hostIn.hasInstrument() ? "true" : "false"));

        syncInstrumentUiFromHost();
        syncTimelineRulerFormatFromSession();
        syncArrangementSnapUiFromSession();

        // Selection lives in the piano roll and changes from many gestures; poll it here instead of
        // threading a change callback through every selection mutation.
        refreshSelectedNoteVelocityFields();
        refreshSelectedNoteLengthField();
        refreshMidiChannelDiagnostics();
        startTimerHz(10);
    }

    ~Body() override
    {
        if (instrumentTrackForClipBind_ != nullptr)
            instrumentTrackForClipBind_->removeChangeListener(this);

        stopTimer();
    }

    void syncInstrumentUiFromHost()
    {
        applyInstrumentUiState();
        refreshTimelineSampleRateOnTrack();
        if (auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
        {
            rv->setSessionTimelineContext(
                boundTimelineClip_,
                sessionForRoll_,
                transportForRoll_,
                deviceManagerForRoll_,
                instrumentTrackForClipBind_,
                mainTimelineViewportForRoll_);
            applyPianoRollPitchRangeForInstrument(*rv, instrumentTrackForClipBind_);
            pushTransportGestureBlockToRoll();
            pushRowsModeToRoll();
        }
    }

    void syncTimelineRulerFormatFromSession()
    {
        if (sessionForRoll_ == nullptr)
        {
            timelineRulerFormatCombo_.setSelectedId(Session::kTimelineRulerFormatComboIdBarsBeats,
                                                    juce::dontSendNotification);
            timelineRulerFormatCombo_.setEnabled(false);
            timelineRulerFormatCombo_.setTooltip("Clip-bound session required to share ruler format with the main window.");
            syncArrangementSnapUiFromSession();
            return;
        }

        const int id = sessionForRoll_->getTimelineRulerTimeDisplay()
                               == Session::TimelineRulerTimeDisplay::MusicalBarsBeats
                           ? Session::kTimelineRulerFormatComboIdBarsBeats
                           : Session::kTimelineRulerFormatComboIdSeconds;
        timelineRulerFormatCombo_.setSelectedId(id, juce::dontSendNotification);
        timelineRulerFormatCombo_.setEnabled(true);
        timelineRulerFormatCombo_.setTooltip("Timeline ruler time format (shared with the main arrangement).");

        if (auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
        {
            rv->repaint();
        }
        syncArrangementSnapUiFromSession();
    }

    void bindExternal(ExperimentalMidiPattern* p,
                      InstrumentMidiClip* timelineClip,
                      InstrumentTrackController* trackForClipGate,
                      Session* session,
                      Transport* transport,
                      juce::AudioDeviceManager* deviceManager,
                      const TimelineViewportModel* mainTimelineViewport)
    {
        InstrumentTrackController* const gatePtr = (p != nullptr) ? trackForClipGate : nullptr;
        if (externalPattern_ == p && instrumentTrackForClipBind_ == gatePtr && boundTimelineClip_ == timelineClip
            && sessionForRoll_ == session && transportForRoll_ == transport && deviceManagerForRoll_ == deviceManager
            && mainTimelineViewportForRoll_ == mainTimelineViewport)
        {
            persistentInstrumentClipIdForRebind_ = (timelineClip != nullptr)
                                                         ? static_cast<std::uint64_t>(timelineClip->id)
                                                         : std::uint64_t{0};
            syncInstrumentUiFromHost();
            syncTimelineRulerFormatFromSession();
            return;
        }

        // Musical undo replaces `InstrumentMidiClip` heap objects; `boundTimelineClip_` may dangle until we
        // rebind. Do not read `boundTimelineClip_->id` or sync into a stale clip — use the last stored id.
        std::optional<int> preserveVerticalPitchScrollTopMidi;
        if (auto* oldRoll = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
        {
            if (p != nullptr && timelineClip != nullptr && persistentInstrumentClipIdForRebind_ != std::uint64_t{0}
                && static_cast<InstrumentMidiClipId>(persistentInstrumentClipIdForRebind_) == timelineClip->id)
            {
                preserveVerticalPitchScrollTopMidi = oldRoll->topVisibleMidiPitch();
                if constexpr (undo_diagnostic::kUndoDiag)
                {
                    writeUndoDiagnosticLogLine(
                        "[UndoDiag] bindExternal preserve pitch topMidi="
                        + juce::String(*preserveVerticalPitchScrollTopMidi) + " clipId="
                        + juce::String(static_cast<juce::int64>(timelineClip->id)));
                }
            }
        }

        if (auto* oldRoll = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
        {
            if (boundTimelineClip_ != nullptr && instrumentTrackForClipBind_ != nullptr
                && persistentInstrumentClipIdForRebind_ != std::uint64_t{0})
            {
                InstrumentMidiClip* const live = instrumentTrackForClipBind_->getClipById(
                    static_cast<InstrumentMidiClipId>(persistentInstrumentClipIdForRebind_));
                if (live == boundTimelineClip_)
                {
                    oldRoll->syncViewportToBoundClip();
                }
            }
        }

        externalPattern_ = p;
        InstrumentTrackController* const oldInstrumentTrackGate = instrumentTrackForClipBind_;
        instrumentTrackForClipBind_ = gatePtr;
        if (oldInstrumentTrackGate != instrumentTrackForClipBind_)
        {
            if (oldInstrumentTrackGate != nullptr)
                oldInstrumentTrackGate->removeChangeListener(this);

            if (instrumentTrackForClipBind_ != nullptr)
                instrumentTrackForClipBind_->addChangeListener(this);
        }

        if (oldInstrumentTrackGate != instrumentTrackForClipBind_)
        {
            // New track binding: default rows to Drum Names when the instrument exposes readable
            // drum names (e.g. a loaded Groove Agent kit), else Piano. A later manual pick wins.
            userRowsModeOverride_ = false;
            const bool hasDrumNames = instrumentTrackForClipBind_ != nullptr
                                      && instrumentTrackForClipBind_->hasAnyEffectiveDrumLabels();
            rowsBox_.setSelectedId(hasDrumNames ? 2 : 1, juce::dontSendNotification);
        }
        if (instrumentTrackForClipBind_ != nullptr)
        {
            // The kit may have been picked in the already-open native editor after the last probe;
            // re-probe now so labels (and the Drum Names auto-switch) arrive shortly after opening.
            instrumentTrackForClipBind_->requestPluginDrumNameProbeIfUnlabeled();
        }

        boundTimelineClip_ = timelineClip;
        persistentInstrumentClipIdForRebind_ = (timelineClip != nullptr)
                                                   ? static_cast<std::uint64_t>(timelineClip->id)
                                                   : std::uint64_t{0};
        sessionForRoll_ = session;
        transportForRoll_ = transport;
        deviceManagerForRoll_ = deviceManager;
        mainTimelineViewportForRoll_ = mainTimelineViewport;
        if (p != nullptr && timelineClip != nullptr)
        {
            ExperimentalMidiPatternPlayer::writeMidiEditorLogLine(
                "midi-editor: bindExternal patternPtr=" + ptrToLog(p) + " noteCount="
                + juce::String((int)p->timelineNotes.size()) + " clipStart="
                + juce::String(timelineClip->startSamples)
                + " clipLength=" + juce::String(timelineClip->lengthSamples));
        }
        rebuildPlayerAndRoll(preserveVerticalPitchScrollTopMidi);
        syncInstrumentUiFromHost();
        syncTimelineRulerFormatFromSession();
        if constexpr (undo_diagnostic::kUndoDiag)
        {
            writeUndoDiagnosticLogLine(
                "[UndoDiag] midi-editor bindExternal storedClipId="
                + juce::String(static_cast<juce::int64>(persistentInstrumentClipIdForRebind_)) + " patternPtr="
                + ptrToLog(p) + " timelineNotes="
                + (p != nullptr ? juce::String((int)p->timelineNotes.size()) : juce::String("-")));
        }
    }

    void refreshTimelineSampleRateOnTrack()
    {
        double sr = 48000.0;
        if (deviceManagerForRoll_ != nullptr)
        {
            if (juce::AudioIODevice* d = deviceManagerForRoll_->getCurrentAudioDevice())
            {
                const double r = d->getCurrentSampleRate();
                if (r > 0.0 && std::isfinite(r))
                {
                    sr = r;
                }
            }
        }
        if (instrumentTrackForClipBind_ != nullptr)
        {
            instrumentTrackForClipBind_->setTimelineSampleRate(sr);
        }
    }

    void unbindExternal()
    {
        if (externalPattern_ == nullptr && boundTimelineClip_ == nullptr)
        {
            return;
        }
        if (auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
        {
            if (boundTimelineClip_ != nullptr)
            {
                rv->syncViewportToBoundClip();
            }
        }
        externalPattern_ = nullptr;
        if (instrumentTrackForClipBind_ != nullptr)
        {
            instrumentTrackForClipBind_->removeChangeListener(this);
        }
        instrumentTrackForClipBind_ = nullptr;
        boundTimelineClip_ = nullptr;
        persistentInstrumentClipIdForRebind_ = 0;
        cohortBinds_.clear();
        activeCohortMemberHandler_ = nullptr;
        activeAuditionHost_ = nullptr;
        releaseExtraAuditionPlayers();
        sessionForRoll_ = nullptr;
        transportForRoll_ = nullptr;
        deviceManagerForRoll_ = nullptr;
        mainTimelineViewportForRoll_ = nullptr;
        rebuildPlayerAndRoll();
        syncInstrumentUiFromHost();
        syncTimelineRulerFormatFromSession();
        syncArrangementSnapUiFromSession();
    }

    void snapshotOpenClipViewportFromRoll() noexcept
    {
        if (auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
        {
            if (boundTimelineClip_ != nullptr)
            {
                rv->syncViewportToBoundClip();
            }
        }
    }

    [[nodiscard]] MidiEditorWorkspaceUiState captureWorkspaceUiStateFromBody() const noexcept
    {
        MidiEditorWorkspaceUiState s;
        if (const auto* rv = dynamic_cast<const ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
        {
            s.topVisibleMidiPitch = rv->topVisibleMidiPitch();
            s.velocityLaneHeight = rv->velocityLaneHeightPreference();
        }
        s.rowLabelMode = juce::jlimit(1, 2, rowsBox_.getSelectedId());
        return s;
    }

    void applyWorkspaceUiStateToBody(const MidiEditorWorkspaceUiState& s) noexcept
    {
        if (s.rowLabelMode == 1 || s.rowLabelMode == 2)
        {
            // Pin as a user pick so a later async drum-label probe cannot flip the restored mode.
            userRowsModeOverride_ = true;
            rowsBox_.setSelectedId(s.rowLabelMode, juce::dontSendNotification);
            pushRowsModeToRoll();
        }
        if (auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
        {
            if (s.velocityLaneHeight >= 0)
            {
                rv->setVelocityLaneHeightPreference(s.velocityLaneHeight);
            }
            if (s.topVisibleMidiPitch >= 0)
            {
                rv->restoreVerticalPitchScrollToPriorTopPitch(s.topVisibleMidiPitch);
            }
        }
    }

    [[nodiscard]] ExperimentalMidiPattern& activePattern() noexcept
    {
        return externalPattern_ != nullptr ? *externalPattern_ : pattern_;
    }

    [[nodiscard]] const ExperimentalMidiPattern& activePattern() const noexcept
    {
        return externalPattern_ != nullptr ? *externalPattern_ : pattern_;
    }

    /// Scratch mode (no clip) uses the window host on purpose. A bound event with no destination
    /// returns null so audition stays silent instead of borrowing another event's instrument.
    [[nodiscard]] ExperimentalInstrumentHost* boundAuditionHost() const noexcept
    {
        if (externalPattern_ != nullptr)
        {
            return activeAuditionHost_;
        }
        return &host_;
    }

    [[nodiscard]] bool editorInstrumentGate() const noexcept
    {
        ExperimentalInstrumentHost* const host = boundAuditionHost();
        if (host == nullptr)
        {
            return false;
        }
        if (externalPattern_ != nullptr && instrumentTrackForClipBind_ != nullptr)
        {
            // Plugin state comes from the active event's destination host: for an Instrument row
            // that is the row's own host; for a `TrackKind::Midi` row it is the routed `MIDI To`
            // destination. Power/mute stay per-source, so muting a MIDI track also silences its audition.
            const auto* tr = instrumentTrackForClipBind_;
            return host->hasInstrument() && tr->isPowerOn() && !tr->isMuted();
        }
        return host->hasInstrument();
    }

    /// Resolves what the status line describes (TrackId-backed, message thread only): the bound
    /// row's kind and, for `TrackKind::Midi`, its `MIDI To` destination row. Plugin state is the
    /// window's bound host — the destination's host for MIDI rows (see `editorInstrumentGate`).
    [[nodiscard]] midi_editor_text::BoundTrackStatus resolveBoundTrackStatus() const
    {
        midi_editor_text::BoundTrackStatus s;
        if (ExperimentalInstrumentHost* const host = boundAuditionHost())
        {
            s.instrumentLoaded = host->hasInstrument();
            s.instrumentName = host->getInstrumentNameForUi();
        }
        if (sessionForRoll_ == nullptr || instrumentTrackForClipBind_ == nullptr)
        {
            return s;
        }
        const TrackId tid = instrumentTrackForClipBind_->getExperimentalInstrumentDomainTrackId();
        if (tid == kInvalidTrackId)
        {
            return s;
        }
        const auto snap = sessionForRoll_->loadSessionSnapshotForAudioThread();
        if (snap == nullptr)
        {
            return s;
        }
        const int ix = snap->findTrackIndexById(tid);
        if (ix < 0 || snap->getTrack(ix).getKind() != TrackKind::Midi)
        {
            return s;
        }
        s.isMidiTrack = true;
        const TrackId destId = snap->getTrack(ix).getMidiDestinationTrackId();
        const int dix = destId != kInvalidTrackId ? snap->findTrackIndexById(destId) : -1;
        if (dix >= 0 && snap->getTrack(dix).getKind() == TrackKind::Instrument)
        {
            s.hasDestination = true;
            s.destinationTrackName = snap->getTrack(dix).getName();
        }
        else
        {
            // Deleted/invalid destination: repaired-disconnected semantics — never show a plugin
            // that is no longer reachable from this source.
            s.instrumentLoaded = false;
            s.instrumentName.clear();
        }
        return s;
    }

    void applyInstrumentUiState()
    {
        const bool clipBound = externalPattern_ != nullptr && instrumentTrackForClipBind_ != nullptr;
        const bool canPlayPattern = editorInstrumentGate();
        ExperimentalInstrumentHost* const statusHost = boundAuditionHost();
        const juce::String instrumentName = statusHost != nullptr ? statusHost->getInstrumentNameForUi()
                                                                  : juce::String();
        const juce::String requiredKitForUi
            = clipBound && instrumentTrackForClipBind_ != nullptr
                  ? instrumentTrackForClipBind_->getRequiredKitName()
                  : juce::String();
        const bool changed = !instrumentUiInitialized_ || (canPlayPattern != lastPlayGate_)
                             || (instrumentName != lastInstrumentName_)
                             || (requiredKitForUi != lastRequiredKitName_);
        instrumentUiInitialized_ = true;
        lastPlayGate_ = canPlayPattern;
        lastInstrumentName_ = instrumentName;
        lastRequiredKitName_ = requiredKitForUi;

        const bool clipTimelineBound =
            externalPattern_ != nullptr && boundTimelineClip_ != nullptr;
        exportButton_.setEnabled(clipTimelineBound);

        juce::String instPart;
        if (!clipBound)
        {
            instPart = (statusHost != nullptr && statusHost->hasInstrument())
                           ? (instrumentName.isNotEmpty() ? (juce::String("Instrument: ") + instrumentName)
                                                          : juce::String("Instrument: (loaded)"))
                           : juce::String("No instrument loaded");
        }
        else
        {
            // Phase B.1: destination-aware wording (`midi_editor_text`); power/mute overrides
            // keep their old phrasing and stay per-source.
            const auto* tr = instrumentTrackForClipBind_;
            const midi_editor_text::BoundTrackStatus status = resolveBoundTrackStatus();
            const bool playable = status.isMidiTrack
                                      ? (status.hasDestination && status.instrumentLoaded)
                                      : status.instrumentLoaded;
            if (!playable || tr == nullptr)
            {
                instPart = midi_editor_text::buildInstrumentStatusLine(status);
            }
            else if (!tr->isPowerOn())
            {
                instPart = status.isMidiTrack ? juce::String("MIDI track powered off (playback disabled)")
                                              : juce::String("Instrument track powered off (playback disabled)");
            }
            else if (tr->isMuted())
            {
                instPart = status.isMidiTrack ? juce::String("MIDI track muted (playback disabled)")
                                              : juce::String("Instrument track muted (playback disabled)");
            }
            else
            {
                instPart = midi_editor_text::buildInstrumentStatusLine(status);
            }
        }

        juce::String kitLine;
        if (clipBound)
        {
            const auto* trk = instrumentTrackForClipBind_;
            if (trk != nullptr && trk->getRequiredKitName().isNotEmpty())
            {
                if (!trk->isInstrumentLoaded())
                {
                    kitLine = "\nRequired kit: " + trk->getRequiredKitName() + " (Groove Agent not loaded)";
                }
                else
                {
                    kitLine = "\nLoad kit in Groove Agent: " + trk->getRequiredKitName();
                }
            }
        }

        const juce::Colour labelColour =
            canPlayPattern ? juce::Colour(0xffc8c8d8) : juce::Colour(0xffffaa88);

        // Status only (instrument name / gate reason / required kit). The old I3f prototype
        // explainer and "Debug Preview" timing notes were removed with the debug preview UI.
        modeLabel_.setText(instPart + kitLine, juce::dontSendNotification);
        modeLabel_.setColour(juce::Label::textColourId, labelColour);

        if (!changed)
        {
            return;
        }

        ExperimentalMidiPatternPlayer::writeMidiEditorLogLine(
            juce::String("midi-editor: instrument state changed canPlay=") + (canPlayPattern ? "true" : "false")
            + " name=\"" + instrumentName + "\"");
        if (!canPlayPattern)
        {
            ExperimentalMidiPatternPlayer::writeMidiEditorLogLine(
                "midi-editor: instrument unavailable, playback disabled");
        }
        else
        {
            ExperimentalMidiPatternPlayer::writeMidiEditorLogLine(
                "midi-editor: instrument available name=\"" + instrumentName + "\"");
        }
    }

    // --- Responsive toolbar (decisions in MidiEditorToolbarLayout.h) -----------------------
    // Fixed control widths shared by the width plan and the actual layout.
    static constexpr int kSelectedNoteLabelW = 26;
    static constexpr int kSelectedNoteFieldW = 34;
    // Len holds `n.p.q.r`, so it needs more room than the two byte fields.
    static constexpr int kSelectedNoteLengthFieldW = 78;
    static constexpr int kSnapToggleW = 52;
    static constexpr int kSnapGapPx = 4;
    static constexpr int kSnapComboW = 118;
    static constexpr int kToolbarSideInsetPx = 6;

    /// Preferred `Remap` button width from its rendered label + padding, so the complete word
    /// is always visible regardless of font/scaling.
    [[nodiscard]] int remapButtonPreferredWidth() const
    {
        auto& lf = midiChannelMenuButton_.getLookAndFeel();
        const juce::Font f = lf.getTextButtonFont(
            const_cast<juce::TextButton&>(midiChannelMenuButton_),
            midi_editor_toolbar::kRowHeightPx - 8);
        const int textW =
            juce::GlyphArrangement::getStringWidthInt(f, midiChannelMenuButton_.getButtonText());
        return midi_editor_toolbar::textButtonPreferredWidth(textW, 56);
    }

    /// Larger spacing between conceptual groups (metadata only: it travels with the control that
    /// follows it and is dropped at a row start — a group is never an indivisible layout unit).
    static constexpr int kGroupGapPx = 12;

    /// One toolbar control in the stable logical order: its component, complete preferred width,
    /// group spacing before it, and the per-kind vertical inset the old single-row layout used.
    struct ToolbarControl
    {
        juce::Component* comp = nullptr;
        int width = 0;
        int gapBefore = 0;
        bool visible = true;
        int verticalInset = 2;
    };

    /// All fixed-width toolbar controls in their stable logical order. The two flexible status
    /// labels (channel readout + mode/status) are not flow items: they absorb the remainder of
    /// the last row and may shrink; buttons never do. A hidden `Fit Drums` contributes neither
    /// width nor spacing.
    [[nodiscard]] std::vector<ToolbarControl> toolbarControls()
    {
        return {
            // Keep on top first: always on the top row, never overlapping (flow layout).
            { &keepOnTopButton_, 24, 0, true, 2 },
            { &selectedNoteVelLabel_, kSelectedNoteLabelW, kGroupGapPx, true, 4 },
            { &selectedNoteVelField_, kSelectedNoteFieldW, 0, true, 3 },
            { &selectedNoteOffLabel_, kSelectedNoteLabelW, 0, true, 4 },
            { &selectedNoteOffField_, kSelectedNoteFieldW, 0, true, 3 },
            { &selectedNoteLenLabel_, kSelectedNoteLabelW, 0, true, 4 },
            { &selectedNoteLenField_, kSelectedNoteLengthFieldW, 0, true, 3 },
            { &transportPlayButton_, 58, 0, true, 2 },
            { &transportStopButton_, 52, 0, true, 2 },
            { &recordButton_, 72, 0, true, 2 },
            { &arrangementSnapToggle_, kSnapToggleW, kGroupGapPx, true, 2 },
            { &arrangementSnapResolutionCombo_, kSnapComboW, kSnapGapPx, true, 2 },
            { &displayLabel_, 52, 0, true, 4 },
            { &displayBox_, 72, 0, true, 2 },
            { &rowsLabel_, 40, 0, true, 4 },
            { &rowsBox_, 104, 0, true, 2 },
            { &timelineRulerFormatCombo_, 128, 0, true, 2 },
            { &followPlayheadToggle_, 72, 0, true, 2 },
            { &fitDrumsButton_, 78, 0, fitDrumsButton_.isVisible(), 2 },
            { &exportButton_, 96, kGroupGapPx, true, 2 },
            { &midiChannelMenuButton_, remapButtonPreferredWidth(), 0, true, 2 },
        };
    }

    [[nodiscard]] static std::vector<midi_editor_toolbar::ToolbarItem>
    toToolbarItems(const std::vector<ToolbarControl>& controls)
    {
        std::vector<midi_editor_toolbar::ToolbarItem> items(controls.size());
        for (size_t i = 0; i < controls.size(); ++i)
        {
            items[i] = { controls[i].width, controls[i].gapBefore, controls[i].visible };
        }
        return items;
    }

    /// Rows the toolbar occupies at `clientWidth` (pure function of width — cannot oscillate).
    [[nodiscard]] int toolbarRowsForWidth(const int clientWidth)
    {
        const int availableW = juce::jmax(0, clientWidth - 2 * kToolbarSideInsetPx);
        return midi_editor_toolbar::rowCountOf(
            midi_editor_toolbar::flowLayout(availableW, toToolbarItems(toolbarControls())));
    }

    [[nodiscard]] int currentToolbarHeight()
    {
        return midi_editor_toolbar::toolbarHeightForRows(toolbarRowsForWidth(getWidth()));
    }

    void resized() override
    {
        auto a = getLocalBounds();

        // Per-control flow (MidiEditorToolbarLayout.h): every visible control keeps its complete
        // preferred width; a control that no longer fits starts the next row individually.
        const auto controls = toolbarControls();
        const auto items = toToolbarItems(controls);
        const int availableW = juce::jmax(0, a.getWidth() - 2 * kToolbarSideInsetPx);
        const auto placements = midi_editor_toolbar::flowLayout(availableW, items);
        const int rows = midi_editor_toolbar::rowCountOf(placements);

        // Two rows is the supported narrow layout: keep the window from shrinking below the
        // computed two-row minimum (derived from the visible control widths and spacing) so the
        // second row wraps instead of clipping. Height minimum stays free (shrink-wrap steer).
        {
            int minClientW =
                midi_editor_toolbar::minimumWidthForRows(items, midi_editor_toolbar::kMaxRows)
                + 2 * kToolbarSideInsetPx;
            if (auto* win = dynamic_cast<juce::ResizableWindow*>(getTopLevelComponent()))
            {
                // Never wider than the screen's work area allows (small laptop): the window must
                // stay fully on screen and resizable; the toolbar then clips at its right end.
                // Same rule as window_screen_fit: half the work area when the toolbar minimum is wider.
                const int maxClientW = window_screen_fit::maxClientSizeFor(*win).x;
                if (minClientW > maxClientW)
                {
                    minClientW = juce::jmax(1, maxClientW / 2);
                }
                if (auto* c = win->getConstrainer(); c != nullptr && c->getMinimumWidth() != minClientW)
                {
                    win->setResizeLimits(minClientW, 1, 10000, 10000);
                }
            }
        }

        auto toolbarAll = a.removeFromTop(midi_editor_toolbar::toolbarHeightForRows(rows));
        int lastRowEndX = 0;
        for (size_t i = 0; i < controls.size(); ++i)
        {
            const auto& p = placements[i];
            if (!p.placed)
            {
                continue;
            }
            const juce::Rectangle<int> cell(kToolbarSideInsetPx + p.x,
                                            toolbarAll.getY() + p.row * midi_editor_toolbar::kRowHeightPx + 4,
                                            p.width,
                                            midi_editor_toolbar::kRowHeightPx - 8);
            controls[i].comp->setBounds(cell.reduced(0, controls[i].verticalInset));
            if (p.row == rows - 1)
            {
                lastRowEndX = juce::jmax(lastRowEndX, p.x + p.width);
            }
        }

        // Flexible status labels take the remainder of the last row: the channel readout is
        // capped so the mode/status text keeps a usable strip; at narrow widths the readout
        // shrinks to nothing rather than pushing anything off the bar.
        {
            juce::Rectangle<int> rest(kToolbarSideInsetPx + lastRowEndX,
                                      toolbarAll.getY() + (rows - 1) * midi_editor_toolbar::kRowHeightPx + 4,
                                      juce::jmax(0, availableW - lastRowEndX),
                                      midi_editor_toolbar::kRowHeightPx - 8);
            midiChannelReadoutLabel_.setBounds(
                rest.removeFromLeft(juce::jlimit(0, 320, rest.getWidth() - 150)).reduced(4, 0));
            modeLabel_.setBounds(rest.reduced(8, 0));
        }

        // Final authoritative content rectangle: `a` is exactly the editor bounds minus the FINAL
        // toolbar height (rows × fixed row height) — a pure height partition with no remainder
        // (`midi_editor_toolbar::editorContentHeight`). The roll is sized to the viewport's OUTER
        // bounds, never to `getMaximumVisibleWidth/Height()`: those are scrollbar-state-dependent,
        // and during a width-only shrink the transient horizontal scrollbar (computed against the
        // roll's stale, wider size) used to leak its thickness into the roll's height — the roll
        // came up short, leaving a grey strip and lifting the bottom-anchored velocity/CC lanes.
        // The roll always fills the viewport exactly (pitch and time scrolling are internal), so
        // no scrollbar is ever legitimately needed and vertical geometry stays a function of
        // height + row count alone.
        viewport_.setBounds(a);

        if (auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
        {
            const int rw = juce::jmax(1, viewport_.getWidth());
            const int rh = juce::jmax(
                1, midi_editor_toolbar::editorContentHeight(getLocalBounds().getHeight(), rows));
            rv->setSize(rw, rh);
            viewport_.setViewPosition(viewport_.getViewPositionX(), 0);

            ExperimentalMidiPatternPlayer::writeMidiEditorLogLine(
                "midi-editor: resized viewportBounds=" + viewport_.getBounds().toString()
                + " toolbarRows=" + juce::String(rows) + " viewArea="
                + juce::String(viewport_.getViewWidth()) + "x" + juce::String(viewport_.getViewHeight())
                + " viewPos=" + viewport_.getViewPosition().toString()
                + " rollBounds=" + rv->getBounds().toString() + " boundExternal="
                + juce::String(externalPattern_ != nullptr ? "true" : "false") + " patternPtr="
                + ptrToLog(&activePattern()) + " externalPatternPtr=" + ptrToLog(externalPattern_)
                + " noteCount=" + juce::String((int)activePattern().timelineNotes.size()) + " visibleStart="
                + juce::String(rv->getViewportVisibleStartSamples()) + " spp="
                + juce::String(rv->getViewportSamplesPerPixel()));
        }
        pushActiveSideStripWidthToRoll();
        layoutMidiSideStripChrome();
    }

    void setArrangementSnapToolbarSyncHandler(std::function<void()> fn)
    {
        arrangementSnapToolbarSyncHandler_ = std::move(fn);
    }

    void syncArrangementSnapUiFromSession();
    void handleArrangementSnapControlsChangedByUser();

private:
    // collapsible_side_strip::Host (stable Body owns strip chrome + per-mode widths, like `TransportControlsContent`).
    [[nodiscard]] int getSideStripWidth() const noexcept override { return midiRollActiveSideStripTotal(); }
    void setSideStripWidth(int w) noexcept override { midiRollSetActiveSideStripTotal(w); }
    [[nodiscard]] int getSideStripMaxWidth() const noexcept override { return midiRollActiveSideStripMax(); }
    [[nodiscard]] int getSideStripDefaultWidth() const noexcept override;
    void sideStripLayoutChanged() override;

    void pushActiveSideStripWidthToRoll();
    void layoutMidiSideStripChrome();
    [[nodiscard]] int midiRollActiveSideStripTotal() const noexcept;
    [[nodiscard]] int midiRollActiveSideStripMax() const noexcept;
    void midiRollSetActiveSideStripTotal(int w) noexcept;

    void timerCallback() override;
    void changeListenerCallback(juce::ChangeBroadcaster* source) override;
    void setTransportCommands(ExperimentalMidiTransportCommands commands);
    void pushTransportGestureBlockToRoll();
    void applyInstrumentUndoGatewayToRoll();
    [[nodiscard]] bool canUseInstrumentUndo() const noexcept;
    void setInstrumentMusicalUndoUi(
        std::function<void(const juce::String&, std::function<bool()>)> onUndoableEdit,
        std::function<void()> onUndoShortcut,
        std::function<void()> onRedoShortcut);
    [[nodiscard]] bool handleTopLevelShortcut(const juce::KeyPress& key);
    void notifyExternalTransportSeek(std::int64_t targetSample) noexcept;
    void showSavingProjectToast();

    [[nodiscard]] std::optional<std::uint64_t> getBoundInstrumentClipId() const noexcept;

    void pushDisplayToRoll();
    void pushRowsModeToRoll();
    [[nodiscard]] juce::String resolveDrumRowDisplayName(int midiNote, int pluginQueryChannel) const noexcept;
    [[nodiscard]] juce::String resolveDrumRowHoverTooltip(int midiNote, int pluginQueryChannel) const noexcept;
    void beginExportMidi();
    void launchMidiExportFileChooser();

    /// Wires one compact selected-note byte field (label + numeric editor) with Enter = commit,
    /// Escape / focus loss = revert to the displayed selection value.
    void configureSelectedNoteField(juce::Label& label,
                                    juce::TextEditor& field,
                                    const juce::String& text,
                                    const juce::String& tooltip,
                                    bool offField);
    /// Pushes the roll's current selection into the Vel / Off fields (blank when nothing is
    /// selected or the selection mixes values). Never touches a field the user is typing in.
    void refreshSelectedNoteVelocityFields();
    /// Applies the typed value to every selected note as one undoable edit.
    void commitSelectedNoteVelocityField(bool offField);

    /// Same wiring as `configureSelectedNoteField` for the musical **Len** field, which accepts
    /// `n.p.q.r` text instead of a single MIDI byte (see `ExperimentalMidiNoteLengthFormat.h`).
    void configureSelectedNoteLengthField();
    /// Pushes the selection's shared length into the Len field as normalized `n.p.q.r` (blank when
    /// nothing is selected or lengths differ). Never touches the field while the user types in it.
    void refreshSelectedNoteLengthField();
    /// Pushes the selection's *stored* (native) channels, the track's output channel and the
    /// resulting effective channel into the read-only toolbar readout, and re-evaluates whether the
    /// remap commands are available. Read-only: never writes note data.
    void refreshMidiChannelDiagnostics();
    /// The `Ch...` toolbar menu: the two explicit native-channel remap commands, greyed out with an
    /// explanation while the track is `Any (Preserve)` (no single target channel exists).
    void showMidiChannelMenu();
    /// Runs one remap command and reports the outcome in the status label / an alert.
    void performMidiChannelRemap(ExperimentalPianoRollView::ChannelRemapScope scope);

    /// Parses the typed length and applies it to every selected note as one undoable edit. Invalid
    /// text, an unchanged length, or an overlap rejection all leave the notes alone and restore the
    /// displayed value, so the field can never write a partial batch.
    void commitSelectedNoteLengthField();

    /// Useful drum rows = min..max of pitches with non-empty effective drum labels (cached data only).
    /// Pitches used by clip notes are a fallback when no names exist; they never widen a named range,
    /// since stray notes outside the kit would otherwise defeat the fit (Conny feedback).
    [[nodiscard]] std::optional<std::pair<int, int>> computeUsefulDrumPitchRange() const;
    /// "Fit Drums": scroll + resize the editor window so the useful drum rows fit (drum mode only).
    void applyFitDrums();
    void updateFitDrumsButtonState();

    InstrumentTrackController* instrumentTrackForClipBind_ = nullptr;
    InstrumentMidiClip* boundTimelineClip_ = nullptr;
    Session* sessionForRoll_ = nullptr;
    Transport* transportForRoll_ = nullptr;
    juce::AudioDeviceManager* deviceManagerForRoll_ = nullptr;
    const TimelineViewportModel* mainTimelineViewportForRoll_ = nullptr;

    void setOpenCohort(std::vector<ExperimentalMidiEditorWindow::CohortMemberBind> members);
    void setActiveCohortMemberHandler(std::function<void(TrackId, InstrumentMidiClipId)> handler);
    void adoptActiveMember(TrackId trackId, std::uint64_t clipId);
    ExperimentalMidiPatternPlayer* playerForAuditionHost(ExperimentalInstrumentHost* host);
    void releaseExtraAuditionPlayers() noexcept;
    void releaseHeldAuditionPlayers() noexcept;
    void releaseAllAuditionPlayers() noexcept;

    void rebuildPlayerAndRoll(std::optional<int> preserveVerticalPitchScrollTopMidi = std::nullopt)
    {
        if (auto* oldRoll = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
        {
            oldRoll->endActiveAuditionGestureOnMouseUp();
        }
        // Replacing the player releases any active audition previews through the old instance's
        // destructor (Note Offs at the destination/channel captured at Note On).
        releaseExtraAuditionPlayers();
        activeAuditionHost_ = &host_;
        player_ = std::make_unique<ExperimentalMidiPatternPlayer>(host_);
        player_->setPlaybackAllowed([this] { return editorInstrumentGate(); });
        rebuildRollViewOnly();
        resized();
        if (preserveVerticalPitchScrollTopMidi.has_value())
        {
            if (auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
            {
                rv->restoreVerticalPitchScrollToPriorTopPitch(*preserveVerticalPitchScrollTopMidi);
                if constexpr (undo_diagnostic::kUndoDiag)
                {
                    writeUndoDiagnosticLogLine(
                        "[UndoDiag] rebuildPlayerAndRoll restored pitch topMidi="
                        + juce::String(rv->topVisibleMidiPitch()));
                }
            }
        }
        else if (auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
        {
            // Fresh binding: reveal clip content, or start an empty editor at a useful register
            // (middle C; an empty Drum view centres its named rows). Workspace restore may still
            // override this via `applyWorkspaceUiStateToBody`.
            int fallbackCenter = ExperimentalPianoRollView::kDefaultVerticalCenterPitch;
            if (midiRollRowLabelMode_ == 2)
            {
                if (const auto named = computeUsefulDrumPitchRange())
                {
                    fallbackCenter = (named->first + named->second) / 2;
                }
            }
            rv->seedDefaultVerticalScroll(fallbackCenter);
        }
    }

    void rebuildRollViewOnly()
    {
        std::vector<ExperimentalPianoRollView::TimelineClipboardNote> savedClipboard;
        if (auto* oldRoll = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
        {
            oldRoll->endActiveAuditionGestureOnMouseUp();
            oldRoll->copyTimelineClipboard(savedClipboard);
        }
        ExperimentalMidiPattern& ap = activePattern();
        ExperimentalMidiPatternPlayer::writeMidiEditorLogLine(
            "midi-editor: rebuild roll begin activePatternPtr=" + ptrToLog(&ap) + " externalPatternPtr="
            + ptrToLog(externalPattern_) + " internalPatternPtr=" + ptrToLog(&pattern_)
            + " noteCount=" + juce::String((int)ap.timelineNotes.size()));

        auto* roll = new ExperimentalPianoRollView(ap, player_.get());
        applyPianoRollPitchRangeForInstrument(*roll, instrumentTrackForClipBind_);
        // Key-strip / drum-row audition velocities follow the toolbar's current Vel / Off values
        // (spec E); blank fields fall back to the editor defaults.
        roll->setKeyStripAuditionVelocityProvider([this]() -> std::pair<int, int> {
            const juce::String velText = selectedNoteVelField_.getText().trim();
            const juce::String offText = selectedNoteOffField_.getText().trim();
            const int vel = velText.containsOnly("0123456789") && velText.isNotEmpty()
                                ? juce::jlimit(1, 127, velText.getIntValue())
                                : 100;
            const int off = offText.containsOnly("0123456789") && offText.isNotEmpty()
                                ? juce::jlimit(0, 127, offText.getIntValue())
                                : kDefaultMidiNoteOffVelocity;
            return { vel, off };
        });
        roll->setSessionTimelineContext(boundTimelineClip_,
                                        sessionForRoll_,
                                        transportForRoll_,
                                        deviceManagerForRoll_,
                                        instrumentTrackForClipBind_,
                                        mainTimelineViewportForRoll_);
        if (!savedClipboard.empty())
        {
            roll->setTimelineClipboard(std::move(savedClipboard));
        }
        roll->onActiveCohortMemberChanged = [this](const TrackId trackId, const std::uint64_t clipId) {
            adoptActiveMember(trackId, clipId);
        };
        followPlayheadToggle_.setToggleState(
            boundTimelineClip_ != nullptr && boundTimelineClip_->midiRollFollowEnabled,
            juce::dontSendNotification);
        roll->setFollowPlayheadEnabled(followPlayheadToggle_.getToggleState());
        viewport_.setViewedComponent(roll, true);
        roll->setTimelineNotesDisplayComboId(displayBox_.getSelectedId());
        pushTransportGestureBlockToRoll();

        ExperimentalMidiPatternPlayer::writeMidiEditorLogLine(
            "midi-editor: setViewedComponent rollPtr=" + ptrToLog(roll) + " width="
            + juce::String(roll->getWidth()) + " height=" + juce::String(roll->getHeight()));
        applyInstrumentUndoGatewayToRoll();
        pushRowsModeToRoll();
    }

    ExperimentalInstrumentHost& host_;
    ExperimentalMidiPattern pattern_;
    ExperimentalMidiPattern* externalPattern_ = nullptr;
    std::unique_ptr<ExperimentalMidiPatternPlayer> player_;
    struct ExtraAuditionPlayer
    {
        ExperimentalInstrumentHost* host = nullptr;
        std::unique_ptr<ExperimentalMidiPatternPlayer> player;
    };
    std::vector<ExtraAuditionPlayer> extraPlayers_;
    std::vector<ExperimentalMidiEditorWindow::CohortMemberBind> cohortBinds_;
    std::function<void(TrackId, InstrumentMidiClipId)> activeCohortMemberHandler_;
    /// Destination used for status, the play gate, and piano-key audition. The window's `host_`
    /// stays the host the window was constructed with; other destinations get `extraPlayers_`.
    ExperimentalInstrumentHost* activeAuditionHost_ = nullptr;

    bool instrumentUiInitialized_ = false;
    bool lastPlayGate_ = false;
    juce::String lastInstrumentName_;
    juce::String lastRequiredKitName_;

    juce::TextButton transportPlayButton_;
    juce::TextButton transportStopButton_;
    juce::TextButton recordButton_;
    juce::TextButton exportButton_;
    juce::Label selectedNoteVelLabel_;
    juce::TextEditor selectedNoteVelField_;
    juce::Label selectedNoteOffLabel_;
    juce::TextEditor selectedNoteOffField_;
    juce::Label selectedNoteLenLabel_;
    juce::TextEditor selectedNoteLenField_;
    juce::ToggleButton arrangementSnapToggle_;
    juce::ComboBox arrangementSnapResolutionCombo_;
    bool arrangementSnapUiApplyingFromSession_{false};
    std::function<void()> arrangementSnapToolbarSyncHandler_;
    juce::Label displayLabel_;
    juce::ComboBox displayBox_;
    juce::Label rowsLabel_;
    juce::ComboBox rowsBox_;
    juce::ComboBox timelineRulerFormatCombo_;
    juce::TextButton followPlayheadToggle_;
    juce::TextButton fitDrumsButton_;
    juce::TextButton midiChannelMenuButton_;
    KeepOnTopPinButton keepOnTopButton_;
    juce::Label midiChannelReadoutLabel_;
    juce::Label modeLabel_;
    collapsible_side_strip::ResizeSplitter midiRollResizeSplitter_;
    collapsible_side_strip::CollapsedKnob midiRollCollapsedKnob_;
    juce::Viewport viewport_;

    std::unique_ptr<juce::FileChooser> midiExportChooser_;

    std::function<void(const juce::String&, std::function<bool()>)> instrumentUndoableMutate_;
    std::function<void()> onGlobalUndoRequested_;
    std::function<void()> onGlobalRedoRequested_;
    /// Stable clip id for post–instrument-undo rebind. Never read `boundTimelineClip_->id` after the
    /// controller may have freed clip storage (`applyExperimentalInstrumentMusicalUndoBlock`).
    std::uint64_t persistentInstrumentClipIdForRebind_ = 0;

    /// Stable per–row-mode strip totals (content + splitter); survives piano roll rebuilds.
    int midiRollSideStripTotalPiano_ =
        ExperimentalPianoRollView::kMidiEditorKeyboardLaneWidthPianoDefault + collapsible_side_strip::kSplitterWidth;
    int midiRollSideStripTotalDrum_ = ExperimentalPianoRollView::kMidiEditorKeyboardLaneWidthDrumNamesDefault
                                      + collapsible_side_strip::kSplitterWidth;
    /// 1 = piano row labels, 2 = drum names — mirrors `rowsBox_`; selects which total width bucket is active.
    int midiRollRowLabelMode_ = 1;
    /// True once the user manually picked a rows mode for the current track binding; blocks the
    /// drum-name auto-default until the editor binds to a different track.
    bool userRowsModeOverride_ = false;

    ExperimentalMidiTransportCommands transportCommands_{};

    /// Phase B.1: current window title (polled at 10 Hz so a track rename retitles a live window).
    std::function<juce::String()> windowTitleProvider_;

    /// Transient "Saving project" indicator (configured lazily in `showSavingProjectToast`).
    juce::Label savingProjectToastLabel_;
};

void ExperimentalMidiEditorWindow::Body::releaseExtraAuditionPlayers() noexcept
{
    extraPlayers_.clear();
}

void ExperimentalMidiEditorWindow::Body::releaseHeldAuditionPlayers() noexcept
{
    if (player_ != nullptr)
    {
        player_->releaseHeldPreviewsForFocusLoss();
    }
    for (auto& extra : extraPlayers_)
    {
        if (extra.player != nullptr)
        {
            extra.player->releaseHeldPreviewsForFocusLoss();
        }
    }
}

void ExperimentalMidiEditorWindow::Body::releaseAllAuditionPlayers() noexcept
{
    if (player_ != nullptr)
    {
        player_->releaseAllActivePreviews();
    }
    for (auto& extra : extraPlayers_)
    {
        if (extra.player != nullptr)
        {
            extra.player->releaseAllActivePreviews();
        }
    }
}

ExperimentalMidiPatternPlayer* ExperimentalMidiEditorWindow::Body::playerForAuditionHost(
    ExperimentalInstrumentHost* host)
{
    if (host == nullptr)
    {
        return nullptr;
    }
    if (host == &host_)
    {
        return player_.get();
    }
    for (auto& extra : extraPlayers_)
    {
        if (extra.host == host)
        {
            return extra.player.get();
        }
    }
    auto created = std::make_unique<ExperimentalMidiPatternPlayer>(*host);
    created->setPlaybackAllowed([this, host] {
        if (activeAuditionHost_ == host)
        {
            return editorInstrumentGate();
        }
        return host->hasInstrument();
    });
    auto* raw = created.get();
    extraPlayers_.push_back(ExtraAuditionPlayer{ host, std::move(created) });
    return raw;
}

void ExperimentalMidiEditorWindow::Body::setActiveCohortMemberHandler(
    std::function<void(TrackId, InstrumentMidiClipId)> handler)
{
    activeCohortMemberHandler_ = std::move(handler);
}

void ExperimentalMidiEditorWindow::Body::setOpenCohort(
    std::vector<ExperimentalMidiEditorWindow::CohortMemberBind> members)
{
    cohortBinds_ = std::move(members);
    if (auto* ending = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
    {
        // Note Off goes to the player that sent Note On, before a dropped destination is released.
        ending->endActiveAuditionGestureOnMouseUp();
    }
    std::vector<ExtraAuditionPlayer> keptPlayers;
    for (auto& extra : extraPlayers_)
    {
        bool stillUsed = false;
        for (const auto& bind : cohortBinds_)
        {
            if (bind.auditionHost == extra.host)
            {
                stillUsed = true;
                break;
            }
        }
        if (stillUsed)
        {
            keptPlayers.push_back(std::move(extra));
        }
    }
    extraPlayers_ = std::move(keptPlayers);
    auto* roll = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent());
    if (roll == nullptr)
    {
        return;
    }
    std::vector<ExperimentalPianoRollView::CohortMember> rows;
    rows.reserve(cohortBinds_.size());
    ExperimentalInstrumentHost* activeHost = nullptr;
    bool sawActive = false;
    for (const auto& bind : cohortBinds_)
    {
        ExperimentalPianoRollView::CohortMember row;
        row.trackId = bind.trackId;
        row.clipId = bind.clip != nullptr ? static_cast<std::uint64_t>(bind.clip->id) : 0;
        row.trackOrder = bind.trackOrder;
        row.clip = bind.clip;
        row.controller = bind.controller;
        row.auditionPlayer = playerForAuditionHost(bind.auditionHost);
        row.active = bind.clip != nullptr && bind.clip == boundTimelineClip_;
        if (row.active)
        {
            sawActive = true;
            activeHost = bind.auditionHost;
        }
        rows.push_back(row);
    }
    activeAuditionHost_ = sawActive ? activeHost : &host_;
    roll->onActiveCohortMemberChanged = [this](const TrackId trackId, const std::uint64_t clipId) {
        adoptActiveMember(trackId, clipId);
    };
    roll->setCohort(std::move(rows));
    roll->setAuditionPlayer(playerForAuditionHost(activeAuditionHost_));
    applyInstrumentUiState();
}

void ExperimentalMidiEditorWindow::Body::adoptActiveMember(const TrackId trackId, const std::uint64_t clipId)
{
    const ExperimentalMidiEditorWindow::CohortMemberBind* found = nullptr;
    for (const auto& bind : cohortBinds_)
    {
        if (bind.trackId == trackId && bind.clip != nullptr
            && static_cast<std::uint64_t>(bind.clip->id) == clipId)
        {
            found = &bind;
            break;
        }
    }
    if (found == nullptr || found->clip == nullptr)
    {
        return;
    }
    if (found->controller != instrumentTrackForClipBind_)
    {
        if (instrumentTrackForClipBind_ != nullptr)
        {
            instrumentTrackForClipBind_->removeChangeListener(this);
        }
        instrumentTrackForClipBind_ = found->controller;
        if (instrumentTrackForClipBind_ != nullptr)
        {
            instrumentTrackForClipBind_->addChangeListener(this);
        }
    }
    boundTimelineClip_ = found->clip;
    externalPattern_ = &found->clip->pattern;
    persistentInstrumentClipIdForRebind_ = clipId;
    if (auto* roll = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
    {
        // Finish the previous destination before this event's player is installed.
        roll->endActiveAuditionGestureOnMouseUp();
    }
    activeAuditionHost_ = found->auditionHost;
    if (auto* roll = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
    {
        roll->setAuditionPlayer(playerForAuditionHost(activeAuditionHost_));
    }
    refreshTimelineSampleRateOnTrack();
    applyInstrumentUiState();
    refreshSelectedNoteVelocityFields();
    refreshSelectedNoteLengthField();
    refreshMidiChannelDiagnostics();
    if (activeCohortMemberHandler_ != nullptr)
    {
        activeCohortMemberHandler_(trackId, static_cast<InstrumentMidiClipId>(clipId));
    }
}

int ExperimentalMidiEditorWindow::Body::getSideStripDefaultWidth() const noexcept
{
    return midiRollRowLabelMode_ == 2
               ? (ExperimentalPianoRollView::kMidiEditorKeyboardLaneWidthDrumNamesDefault
                  + collapsible_side_strip::kSplitterWidth)
               : (ExperimentalPianoRollView::kMidiEditorKeyboardLaneWidthPianoDefault
                  + collapsible_side_strip::kSplitterWidth);
}

void ExperimentalMidiEditorWindow::Body::sideStripLayoutChanged()
{
    resized();
}

int ExperimentalMidiEditorWindow::Body::midiRollActiveSideStripTotal() const noexcept
{
    return midiRollRowLabelMode_ == 2 ? midiRollSideStripTotalDrum_ : midiRollSideStripTotalPiano_;
}

int ExperimentalMidiEditorWindow::Body::midiRollActiveSideStripMax() const noexcept
{
    return midiRollRowLabelMode_ == 2
               ? (ExperimentalPianoRollView::kMidiEditorKeyboardLaneWidthDrumNamesMax
                  + collapsible_side_strip::kSplitterWidth)
               : (ExperimentalPianoRollView::kMidiEditorKeyboardLaneWidthPianoMax
                  + collapsible_side_strip::kSplitterWidth);
}

void ExperimentalMidiEditorWindow::Body::midiRollSetActiveSideStripTotal(const int w) noexcept
{
    const int nw = juce::jlimit(0, midiRollActiveSideStripMax(), w);
    if (midiRollRowLabelMode_ == 2)
    {
        midiRollSideStripTotalDrum_ = nw;
    }
    else
    {
        midiRollSideStripTotalPiano_ = nw;
    }
}

void ExperimentalMidiEditorWindow::Body::pushActiveSideStripWidthToRoll()
{
    if (auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
    {
        rv->setSideStripTotalWidthForUiOnly(midiRollActiveSideStripTotal());
    }
}

void ExperimentalMidiEditorWindow::Body::layoutMidiSideStripChrome()
{
    const int S = midiRollActiveSideStripTotal();
    const auto vr = viewport_.getBounds();
    const int rh = ExperimentalPianoRollView::kRulerHeight;
    if (S <= 0)
    {
        midiRollResizeSplitter_.setVisible(false);
        midiRollResizeSplitter_.setBounds(0, 0, 0, 0);
        const int kY = vr.getCentreY() - collapsible_side_strip::kCollapsedKnobHeight / 2;
        midiRollCollapsedKnob_.setBounds(
            vr.getX(),
            kY,
            collapsible_side_strip::kCollapsedKnobWidth,
            collapsible_side_strip::kCollapsedKnobHeight);
        midiRollCollapsedKnob_.setVisible(true);
        midiRollCollapsedKnob_.toFront(false);
    }
    else
    {
        midiRollCollapsedKnob_.setVisible(false);
        const int splitW = juce::jmin(collapsible_side_strip::kSplitterWidth, S);
        const int contentW = juce::jmax(0, S - splitW);
        const int bodyH = juce::jmax(0, vr.getHeight() - rh);
        midiRollResizeSplitter_.setBounds(vr.getX() + contentW, vr.getY() + rh, splitW, bodyH);
        midiRollResizeSplitter_.setVisible(true);
        midiRollResizeSplitter_.toFront(false);
    }
}

void ExperimentalMidiEditorWindow::Body::configureSelectedNoteField(juce::Label& label,
                                                                    juce::TextEditor& field,
                                                                    const juce::String& text,
                                                                    const juce::String& tooltip,
                                                                    const bool offField)
{
    addAndMakeVisible(label);
    label.setText(text, juce::dontSendNotification);
    label.setJustificationType(juce::Justification::centredRight);
    label.setColour(juce::Label::textColourId, juce::Colours::lightgrey);
    label.setTooltip(tooltip);

    addAndMakeVisible(field);
    field.setMultiLine(false);
    field.setReturnKeyStartsNewLine(false);
    field.setInputRestrictions(3, "0123456789");
    field.setJustification(juce::Justification::centred);
    field.setFont(juce::Font(juce::FontOptions().withHeight(12.0f)));
    field.setSelectAllWhenFocused(true);
    field.setTooltip(tooltip);
    // Enter/Escape release focus after commit/revert: a TextEditor that keeps focus consumes every
    // later digit keypress as text input, silently killing transport shortcuts (numpad 1) until
    // the user happens to click elsewhere.
    field.onReturnKey = [this, offField, &field] {
        commitSelectedNoteVelocityField(offField);
        field.giveAwayKeyboardFocus();
    };
    field.onEscapeKey = [this, &field] {
        refreshSelectedNoteVelocityFields();
        field.giveAwayKeyboardFocus();
    };
    field.onFocusLost = [this] { refreshSelectedNoteVelocityFields(); };
}

void ExperimentalMidiEditorWindow::Body::refreshSelectedNoteVelocityFields()
{
    ExperimentalPianoRollView::SelectedNotesVelocitySummary s;
    if (const auto* rv = dynamic_cast<const ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
    {
        s = rv->summarizeSelectedNotesVelocities();
    }
    const bool haveSelection = s.selectedCount > 0;

    const auto push = [haveSelection](juce::TextEditor& field, const std::optional<int>& value) {
        field.setEnabled(haveSelection);
        if (field.hasKeyboardFocus(true))
        {
            return;
        }
        const juce::String want = value.has_value() ? juce::String(*value) : juce::String();
        if (field.getText() != want)
        {
            field.setText(want, false);
        }
    };
    push(selectedNoteVelField_, s.velocity);
    push(selectedNoteOffField_, s.offVelocity);
}

void ExperimentalMidiEditorWindow::Body::commitSelectedNoteVelocityField(const bool offField)
{
    auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent());
    juce::TextEditor& field = offField ? selectedNoteOffField_ : selectedNoteVelField_;
    const juce::String text = field.getText().trim();
    if (rv == nullptr || text.isEmpty() || !text.containsOnly("0123456789"))
    {
        refreshSelectedNoteVelocityFields();
        return;
    }
    const int typed = text.getIntValue();
    if (offField)
    {
        rv->applyOffVelocityToSelectedNotes(typed);
    }
    else
    {
        rv->applyVelocityToSelectedNotes(typed);
    }
    refreshSelectedNoteVelocityFields();
}

void ExperimentalMidiEditorWindow::Body::configureSelectedNoteLengthField()
{
    addAndMakeVisible(selectedNoteLenLabel_);
    selectedNoteLenLabel_.setText("Len", juce::dontSendNotification);
    selectedNoteLenLabel_.setJustificationType(juce::Justification::centredRight);
    selectedNoteLenLabel_.setFont(juce::Font(juce::FontOptions().withHeight(12.0f)));
    selectedNoteLenLabel_.setTooltip("Note length as bars.quarters.sixteenths.120ths");

    addAndMakeVisible(selectedNoteLenField_);
    selectedNoteLenField_.setMultiLine(false);
    selectedNoteLenField_.setReturnKeyStartsNewLine(false);
    // Digits and the field separator only; the parser still validates the shape.
    selectedNoteLenField_.setInputRestrictions(16, "0123456789.");
    selectedNoteLenField_.setJustification(juce::Justification::centred);
    selectedNoteLenField_.setFont(juce::Font(juce::FontOptions().withHeight(12.0f)));
    selectedNoteLenField_.setSelectAllWhenFocused(true);
    selectedNoteLenField_.setTooltip("Note length as bars.quarters.sixteenths.120ths");
    // Same focus-release policy as Vel / Off: a TextEditor that keeps focus swallows later
    // keypresses as text and silently kills transport shortcuts (Space, numpad 1).
    selectedNoteLenField_.onReturnKey = [this] {
        commitSelectedNoteLengthField();
        selectedNoteLenField_.giveAwayKeyboardFocus();
    };
    selectedNoteLenField_.onEscapeKey = [this] {
        refreshSelectedNoteLengthField();
        selectedNoteLenField_.giveAwayKeyboardFocus();
    };
    selectedNoteLenField_.onFocusLost = [this] { refreshSelectedNoteLengthField(); };
}

void ExperimentalMidiEditorWindow::Body::refreshSelectedNoteLengthField()
{
    auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent());
    const auto summary = rv != nullptr ? rv->summarizeSelectedNotesDurations()
                                       : ExperimentalPianoRollView::SelectedNotesDurationSummary{};
    const bool haveSelection = summary.selectedCount > 0;
    selectedNoteLenField_.setEnabled(haveSelection);
    if (selectedNoteLenField_.hasKeyboardFocus(true))
    {
        return;
    }
    juce::String want;
    if (rv != nullptr && summary.durationTicks.has_value())
    {
        want = midi_note_length::formatNoteLength(*summary.durationTicks, rv->noteLengthBarGrid());
    }
    if (selectedNoteLenField_.getText() != want)
    {
        selectedNoteLenField_.setText(want, false);
    }
}

void ExperimentalMidiEditorWindow::Body::commitSelectedNoteLengthField()
{
    auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent());
    if (rv == nullptr)
    {
        refreshSelectedNoteLengthField();
        return;
    }
    const auto parsed
        = midi_note_length::parseNoteLength(selectedNoteLenField_.getText(), rv->noteLengthBarGrid());
    if (!parsed.ok)
    {
        // Malformed text never reaches the notes; revert to what the selection actually is.
        refreshSelectedNoteLengthField();
        return;
    }
    rv->applyLengthTicksToSelectedNotes(parsed.ticks);
    // Always re-read from the model: this normalizes the text (0.0.0.120 -> 0.0.1.0), shows the
    // clamped value when the entry was below the minimum, and restores the old value when the batch
    // was rejected for overlap (the roll flashes the forbidden cursor in that case).
    refreshSelectedNoteLengthField();
}

void ExperimentalMidiEditorWindow::Body::refreshMidiChannelDiagnostics()
{
    const auto* rv = dynamic_cast<const ExperimentalPianoRollView*>(viewport_.getViewedComponent());
    const int trackChannel = rv != nullptr ? rv->trackMidiOutputChannel() : kTrackMidiOutputChannelAny;
    const auto summary = rv != nullptr ? rv->summarizeSelectedNotesNativeChannels()
                                       : midi_channel_diag::NativeChannelSummary{};
    const auto text = midi_channel_diag::buildReadoutText(summary, trackChannel);
    if (midiChannelReadoutLabel_.getText() != text.compact)
    {
        midiChannelReadoutLabel_.setText(text.compact, juce::dontSendNotification);
    }
    midiChannelReadoutLabel_.setTooltip(text.tooltip);

    const bool canRemap = rv != nullptr && midi_channel_diag::canRemapToTrackChannel(trackChannel);
    midiChannelMenuButton_.setEnabled(rv != nullptr);
    midiChannelMenuButton_.setTooltip(
        canRemap ? juce::String("Bake the track's MIDI channel (")
                       + juce::String(trackChannel) + ") into the stored notes."
                 : midi_channel_diag::remapUnavailableReason());
}

void ExperimentalMidiEditorWindow::Body::showMidiChannelMenu()
{
    auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent());
    if (rv == nullptr)
    {
        return;
    }
    const int trackChannel = rv->trackMidiOutputChannel();
    const bool canRemap = midi_channel_diag::canRemapToTrackChannel(trackChannel);
    const bool haveSelection = rv->summarizeSelectedNotesNativeChannels().selectedCount > 0;

    constexpr int kRemapSelectedId = 1;
    constexpr int kRemapAllId = 2;

    juce::PopupMenu menu;
    menu.addSectionHeader(juce::String("Track MIDI Channel: ")
                          + midi_channel_diag::trackOutputChannelText(trackChannel));
    if (!canRemap)
    {
        // Explain rather than silently offering two dead items.
        menu.addItem(-1, "Set a fixed channel 1-16 in the Inspector to enable remapping", false, false);
    }
    menu.addItem(kRemapSelectedId,
                 "Remap Selected Notes to Track Channel",
                 canRemap && haveSelection,
                 false);
    menu.addItem(kRemapAllId, "Remap All Notes to Track Channel...", canRemap, false);

    juce::Component::SafePointer<Body> self(this);
    menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(&midiChannelMenuButton_),
                       [self](const int result) {
                           if (self == nullptr)
                           {
                               return;
                           }
                           if (result == kRemapSelectedId)
                           {
                               self->performMidiChannelRemap(
                                   ExperimentalPianoRollView::ChannelRemapScope::SelectedNotes);
                           }
                           else if (result == kRemapAllId)
                           {
                               self->performMidiChannelRemap(
                                   ExperimentalPianoRollView::ChannelRemapScope::AllNotesOnTrack);
                           }
                       });
}

void ExperimentalMidiEditorWindow::Body::performMidiChannelRemap(
    const ExperimentalPianoRollView::ChannelRemapScope scope)
{
    auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent());
    if (rv == nullptr)
    {
        return;
    }
    const bool allScope = scope == ExperimentalPianoRollView::ChannelRemapScope::AllNotesOnTrack;
    const auto outcome = rv->remapNativeChannelsToTrackChannel(scope);
    refreshMidiChannelDiagnostics();

    using R = ExperimentalPianoRollView::ChannelRemapResult;
    switch (outcome.result)
    {
    case R::Applied: {
        const juce::String what = allScope ? "all notes on the track" : "the selected notes";
        ExperimentalMidiPatternPlayer::writeMidiEditorLogLine(
            juce::String("midi-editor: remapped native MIDI channel scope=")
            + (allScope ? "all" : "selected") + " target=" + juce::String(outcome.targetChannel)
            + " changed=" + juce::String(outcome.notesChanged) + "/"
            + juce::String(outcome.notesInScope));
        modeLabel_.setText(juce::String("Remapped ") + juce::String(outcome.notesChanged) + " of "
                               + juce::String(outcome.notesInScope) + " notes in " + what
                               + " to channel " + juce::String(outcome.targetChannel)
                               + " (Ctrl+Z to undo)",
                           juce::dontSendNotification);
        return;
    }
    case R::NoChange:
        modeLabel_.setText(juce::String("Already on channel ") + juce::String(outcome.targetChannel)
                               + ": nothing to remap",
                           juce::dontSendNotification);
        return;
    case R::NothingInScope:
        modeLabel_.setText(allScope ? "No MIDI notes on this track" : "No notes selected",
                           juce::dontSendNotification);
        return;
    case R::NoFixedTrackChannel:
        juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::InfoIcon,
                                               "Remap MIDI channel",
                                               midi_channel_diag::remapUnavailableReason());
        return;
    case R::RejectedOverlap:
        // Two notes would land on the same pitch *and* channel and overlap in time, which the editor
        // treats as one note. Refuse the whole batch instead of silently merging musical content.
        juce::AlertWindow::showMessageBoxAsync(
            juce::AlertWindow::WarningIcon,
            "Remap MIDI channel",
            juce::String("Nothing was changed.\n\nRemapping to channel ")
                + juce::String(outcome.targetChannel)
                + " would put two overlapping notes on the same pitch and channel, which this editor "
                  "treats as a single note. Move or shorten the stacked notes first.");
        return;
    }
}

void ExperimentalMidiEditorWindow::Body::timerCallback()
{
    refreshSelectedNoteVelocityFields();
    refreshSelectedNoteLengthField();
    refreshMidiChannelDiagnostics();
    if (windowTitleProvider_)
    {
        if (auto* win = dynamic_cast<juce::DocumentWindow*>(getTopLevelComponent()))
        {
            const juce::String want = windowTitleProvider_();
            if (want.isNotEmpty() && win->getName() != want)
            {
                win->setName(want);
            }
        }
    }
    if (transportCommands_.transport == nullptr)
    {
        return;
    }
    const bool playing =
        transportCommands_.transport->readPlaybackIntentForUi() == PlaybackIntent::Playing;
    const juce::String want = playing ? "Pause" : "Play";
    if (transportPlayButton_.getButtonText() != want)
    {
        transportPlayButton_.setButtonText(want);
    }
}

void ExperimentalMidiEditorWindow::Body::changeListenerCallback(juce::ChangeBroadcaster* source)
{
    juce::ignoreUnused(source);
    // A shared editor keeps the row mode the user already has. Switching the active event must
    // not flip Piano/Drum labels and jump the vertical layout.
    if (cohortBinds_.size() > 1u)
    {
        updateFitDrumsButtonState();
        if (rowsBox_.getSelectedId() == 2)
        {
            pushRowsModeToRoll();
        }
        return;
    }
    if (rowsBox_.getSelectedId() != 2)
    {
        // Drum names may arrive after the kit finishes loading while the editor already shows the
        // piano roll: auto-switch to Drum Names unless the user manually picked a rows mode.
        if (!userRowsModeOverride_ && instrumentTrackForClipBind_ != nullptr)
        {
            if (instrumentTrackForClipBind_->hasAnyEffectiveDrumLabels())
            {
                rowsBox_.setSelectedId(2, juce::dontSendNotification);
                pushRowsModeToRoll();
            }
            else
            {
                // Still unlabeled: keep asking the host to re-probe (rate-limited in the controller)
                // so a kit picked while both editors are open eventually surfaces its names.
                instrumentTrackForClipBind_->requestPluginDrumNameProbeIfUnlabeled();
            }
        }
        // Drum labels arriving also flip the Fit Drums context even when a pinned rows mode
        // suppresses the Drum Names auto-switch above.
        updateFitDrumsButtonState();
        return;
    }
    pushRowsModeToRoll();
}

void ExperimentalMidiEditorWindow::Body::setTransportCommands(ExperimentalMidiTransportCommands commands)
{
    transportCommands_ = std::move(commands);
    const bool ok = transportCommands_.transport != nullptr;
    transportPlayButton_.setEnabled(ok && static_cast<bool>(transportCommands_.onTogglePlayPause));
    transportStopButton_.setEnabled(ok && static_cast<bool>(transportCommands_.onStop));
    recordButton_.setEnabled(ok && static_cast<bool>(transportCommands_.onToggleRecord));
    pushTransportGestureBlockToRoll();
    // The timer also drives the selected-note Vel / Off fields, so it stays on without transport.
    timerCallback();
    startTimerHz(10);
}

void ExperimentalMidiEditorWindow::Body::pushTransportGestureBlockToRoll()
{
    if (auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
    {
        rv->setTransportGestureBlockPredicate(transportCommands_.isUiInputBlockedByRecording);
    }
}

bool ExperimentalMidiEditorWindow::Body::canUseInstrumentUndo() const noexcept
{
    return externalPattern_ != nullptr && instrumentTrackForClipBind_ != nullptr
           && instrumentTrackForClipBind_->hasInstrumentTrack();
}

void ExperimentalMidiEditorWindow::Body::setInstrumentMusicalUndoUi(
    std::function<void(const juce::String&, std::function<bool()>)> onUndoableEdit,
    std::function<void()> onUndoShortcut,
    std::function<void()> onRedoShortcut)
{
    instrumentUndoableMutate_ = std::move(onUndoableEdit);
    onGlobalUndoRequested_ = std::move(onUndoShortcut);
    onGlobalRedoRequested_ = std::move(onRedoShortcut);
    applyInstrumentUndoGatewayToRoll();
}

void ExperimentalMidiEditorWindow::Body::applyInstrumentUndoGatewayToRoll()
{
    if (auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
    {
        if (instrumentUndoableMutate_)
        {
            rv->setUndoablePatternEditHandler(
                [this](const juce::String& lab, std::function<bool()> m) {
                    if (canUseInstrumentUndo())
                    {
                        instrumentUndoableMutate_(lab, std::move(m));
                    }
                    else
                    {
                        m();
                    }
                });
        }
        else
        {
            rv->setUndoablePatternEditHandler({});
        }
    }
}

std::optional<std::uint64_t> ExperimentalMidiEditorWindow::Body::getBoundInstrumentClipId() const noexcept
{
    if (persistentInstrumentClipIdForRebind_ == 0)
    {
        return std::nullopt;
    }
    return persistentInstrumentClipIdForRebind_;
}

bool ExperimentalMidiEditorWindow::Body::handleTopLevelShortcut(const juce::KeyPress& key)
{
    if (dynamic_cast<juce::TextEditor*>(juce::Component::getCurrentlyFocusedComponent()) != nullptr)
    {
        return false;
    }
    const bool cmd = key.getModifiers().isCommandDown();
    const bool z = (key.getKeyCode() == 'z' || key.getKeyCode() == 'Z');
    const bool y = (key.getKeyCode() == 'y' || key.getKeyCode() == 'Y');
    const bool undoCombo = cmd && !key.getModifiers().isShiftDown() && z;
    const bool redoCombo = cmd && (y || (key.getModifiers().isShiftDown() && z));
    if (undoCombo && onGlobalUndoRequested_)
    {
        onGlobalUndoRequested_();
        return true;
    }
    if (redoCombo && onGlobalRedoRequested_)
    {
        onGlobalRedoRequested_();
        return true;
    }
    if (cmd && !key.getModifiers().isShiftDown()
        && (key.getKeyCode() == 's' || key.getKeyCode() == 'S'))
    {
        if (transportCommands_.onSaveProject)
        {
            transportCommands_.onSaveProject();
            return true;
        }
        return false;
    }
    if (const bool cKey = (key.getKeyCode() == 'c' || key.getKeyCode() == 'C');
        cmd && cKey && !key.getModifiers().isShiftDown())
    {
        if (auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
        {
            if (rv->handleTimelineNotesCopyShortcut())
            {
                return true;
            }
        }
    }
    if (const bool vKey = (key.getKeyCode() == 'v' || key.getKeyCode() == 'V');
        cmd && vKey && !key.getModifiers().isShiftDown())
    {
        if (auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
        {
            if (rv->handleTimelineNotesPasteShortcut())
            {
                return true;
            }
        }
    }
    if ((key.getKeyCode() == juce::KeyPress::deleteKey || key.getKeyCode() == juce::KeyPress::backspaceKey)
        && !key.getModifiers().isAnyModifierKeyDown())
    {
        if (auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
        {
            // CC selection wins so deleting lane points can never delete notes.
            if (rv->handleCcPointsDeleteSelectionShortcut())
            {
                return true;
            }
            if (rv->handleTimelineNotesDeleteSelectionShortcut())
            {
                return true;
            }
        }
    }
    if (midi_transport_shortcuts::isRecordToggleShortcut(key))
    {
        if (transportCommands_.onToggleRecord)
        {
            transportCommands_.onToggleRecord();
            return true;
        }
        return false;
    }
    if (midi_transport_shortcuts::isSpacePlayPauseShortcut(key))
    {
        if (transportCommands_.onTogglePlayPause)
        {
            transportCommands_.onTogglePlayPause();
            return true;
        }
        return false;
    }
    if (midi_transport_shortcuts::isJumpToLeftLocatorShortcut(key))
    {
        if (transportCommands_.onJumpToLeftLocator)
        {
            transportCommands_.onJumpToLeftLocator();
            return true;
        }
        return false;
    }
    return false;
}

void ExperimentalMidiEditorWindow::Body::notifyExternalTransportSeek(const std::int64_t targetSample) noexcept
{
    if (auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
    {
        rv->resetUiPlayheadAnchorToSample(targetSample);
    }
}

// [Message thread] Mirror of the main-window "Saving project" toast: painted immediately (before the
// synchronous project write blocks the message loop), auto-hidden shortly after. Purely informational;
// save errors still surface through the existing alert dialogs.
void ExperimentalMidiEditorWindow::Body::showSavingProjectToast()
{
    if (savingProjectToastLabel_.getParentComponent() == nullptr)
    {
        savingProjectToastLabel_.setText("Saving project", juce::dontSendNotification);
        savingProjectToastLabel_.setJustificationType(juce::Justification::centred);
        savingProjectToastLabel_.setFont(juce::FontOptions(14.0f));
        savingProjectToastLabel_.setColour(juce::Label::backgroundColourId, juce::Colour(0xee2a2a33));
        savingProjectToastLabel_.setColour(juce::Label::textColourId, juce::Colours::white);
        savingProjectToastLabel_.setColour(juce::Label::outlineColourId,
                                           juce::Colours::white.withAlpha(0.25f));
        savingProjectToastLabel_.setInterceptsMouseClicks(false, false);
        addChildComponent(savingProjectToastLabel_);
    }
    constexpr int kToastW = 170;
    constexpr int kToastH = 34;
    savingProjectToastLabel_.setBounds(juce::jmax(0, (getWidth() - kToastW) / 2), 48, kToastW, kToastH);
    savingProjectToastLabel_.setVisible(true);
    savingProjectToastLabel_.toFront(false);
    if (auto* peer = getPeer())
    {
        peer->performAnyPendingRepaintsNow();
    }
    juce::Component::SafePointer<juce::Label> toast(&savingProjectToastLabel_);
    juce::Timer::callAfterDelay(1300, [toast] {
        if (toast != nullptr)
        {
            toast->setVisible(false);
        }
    });
}

void ExperimentalMidiEditorWindow::Body::syncArrangementSnapUiFromSession()
{
    arrangementSnapUiApplyingFromSession_ = true;
    if (sessionForRoll_ == nullptr)
    {
        arrangementSnapToggle_.setToggleState(false, juce::dontSendNotification);
        arrangementSnapResolutionCombo_.setSelectedId(snapResolutionToComboItemId(SnapResolution::Straight_1_4),
                                                       juce::dontSendNotification);
        arrangementSnapToggle_.setEnabled(false);
        arrangementSnapResolutionCombo_.setEnabled(false);
        arrangementSnapUiApplyingFromSession_ = false;
        return;
    }

    const SnapSettings s = sessionForRoll_->getArrangementSnapSettings();
    arrangementSnapToggle_.setEnabled(true);
    arrangementSnapResolutionCombo_.setEnabled(true);
    arrangementSnapToggle_.setToggleState(s.enabled, juce::dontSendNotification);
    // Still editable while off, but dimmed so a shown resolution does not read as active snap.
    arrangementSnapResolutionCombo_.setAlpha(s.enabled ? 1.0f : 0.5f);
    arrangementSnapResolutionCombo_.setSelectedId(snapResolutionToComboItemId(s.resolution),
                                                 juce::dontSendNotification);
    arrangementSnapUiApplyingFromSession_ = false;
}

void ExperimentalMidiEditorWindow::Body::handleArrangementSnapControlsChangedByUser()
{
    if (arrangementSnapUiApplyingFromSession_ || sessionForRoll_ == nullptr)
    {
        return;
    }
    SnapSettings s;
    s.enabled = arrangementSnapToggle_.getToggleState();
    s.resolution = snapResolutionFromComboItemId(arrangementSnapResolutionCombo_.getSelectedId());
    arrangementSnapResolutionCombo_.setAlpha(s.enabled ? 1.0f : 0.5f);
    sessionForRoll_->setArrangementSnapSettings(s);
    if (arrangementSnapToolbarSyncHandler_)
    {
        arrangementSnapToolbarSyncHandler_();
    }
}

void ExperimentalMidiEditorWindow::Body::pushDisplayToRoll()
{
    if (auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
    {
        rv->setTimelineNotesDisplayComboId(displayBox_.getSelectedId());
    }
}

juce::String ExperimentalMidiEditorWindow::Body::resolveDrumRowDisplayName(const int midiNote,
                                                                           const int pluginQueryChannel) const noexcept
{
    juce::ignoreUnused(pluginQueryChannel);

    if (instrumentTrackForClipBind_ == nullptr)
        return {};

    const auto eff = instrumentTrackForClipBind_->getEffectiveDrumLabel(midiNote);
    if (eff.has_value() && eff->first.isNotEmpty())
        return eff->first;

    return {};
}

juce::String ExperimentalMidiEditorWindow::Body::resolveDrumRowHoverTooltip(
    const int midiNote,
    const int pluginQueryChannel) const noexcept
{
    juce::ignoreUnused(midiNote, pluginQueryChannel);
    return {};
}

void ExperimentalMidiEditorWindow::Body::pushRowsModeToRoll()
{
    midiRollRowLabelMode_ = juce::jlimit(1, 2, rowsBox_.getSelectedId());
    if (auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
    {
        rv->setRowLabelMode(midiRollRowLabelMode_);
        rv->setSideStripTotalWidthForUiOnly(midiRollActiveSideStripTotal());
        // Defense-in-depth: never hand a possibly-freed clip pointer to the controller. A cross-track
        // move/delete frees the bound clip object; the presenter detaches the editor synchronously
        // (detachOpenEditorIfBoundClipMissing), but re-resolving by the stored id here means even a
        // stray change callback in between cannot dereference freed memory. A missing clip resolves to
        // nullptr, which pluginNoteNameQueryChannel treats as "use the selected clip".
        const InstrumentMidiClip* safeContextClip = nullptr;
        if (instrumentTrackForClipBind_ != nullptr && persistentInstrumentClipIdForRebind_ != std::uint64_t{ 0 })
        {
            safeContextClip = instrumentTrackForClipBind_->getClipById(
                static_cast<InstrumentMidiClipId>(persistentInstrumentClipIdForRebind_));
        }
        const int pluginCh = instrumentTrackForClipBind_ != nullptr
                                 ? instrumentTrackForClipBind_->pluginNoteNameQueryChannel(safeContextClip)
                                 : 10;
        rv->setRowLabelProvider([this, pluginCh](const int note) {
            return resolveDrumRowDisplayName(note, pluginCh);
        });
        if (rowsBox_.getSelectedId() == 2)
        {
            rv->setRowLabelTooltipProvider([this, pluginCh](const int note) {
                return resolveDrumRowHoverTooltip(note, pluginCh);
            });
        }
        else
        {
            rv->setRowLabelTooltipProvider({});
        }
        rv->setOnCommitRowLabelEdit([this](const int note, juce::String name) {
            if (instrumentTrackForClipBind_ == nullptr)
            {
                return;
            }
            instrumentTrackForClipBind_->setDrumNoteUserOverride(note, std::move(name));
        });
        rv->repaint();
    }
    if (rowsBox_.getSelectedId() == 2)
    {
        int pitchLow = ExperimentalPianoRollView::kFullPitchLow;
        int pitchHigh = ExperimentalPianoRollView::kFullPitchHigh;
        if (auto* rvPitch = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent()))
        {
            pitchLow = rvPitch->pitchLow();
            pitchHigh = rvPitch->pitchHigh();
        }
        int manualLabelled = 0;
        int autoPluginLabelled = 0;
        int blank = 0;
        for (int n = pitchLow; n <= pitchHigh; ++n)
        {
            if (instrumentTrackForClipBind_ == nullptr)
            {
                ++blank;
                continue;
            }

            const auto eff = instrumentTrackForClipBind_->getEffectiveDrumLabel(n);
            if (!eff.has_value() || eff->first.isEmpty())
            {
                ++blank;
            }
            else if (eff->second == DrumLabelSource::manual)
            {
                ++manualLabelled;
            }
            else
            {
                ++autoPluginLabelled;
            }
        }

        ExperimentalMidiPatternPlayer::writeMidiEditorLogLine(
            juce::String{"midi-editor: drum-rows mode=DrumNames labelSource=track_local manualLabelled="}
            + juce::String(manualLabelled) + juce::String{" autoPluginLabelled="} + juce::String(autoPluginLabelled)
            + juce::String{" blank="} + juce::String(blank)
            + juce::String{" gmPercussionFallback=disabled noteFallback=disabled hostMapConsulted=false"
                           " pitchRange="}
            + juce::String(pitchLow) + juce::String{"-"} + juce::String(pitchHigh));
    }
    updateFitDrumsButtonState();
    layoutMidiSideStripChrome();
}

void ExperimentalMidiEditorWindow::Body::updateFitDrumsButtonState()
{
    // Context gate (MidiEditorToolbarLayout.h): `Fit Drums` exists only in an explicit
    // drum-instrument editor context — the bound track carries DAL's drum classification
    // (effective drum labels, manual or plugin-discovered). Melodic instrument tracks and
    // MIDI-only tracks hide it entirely (no layout gap). The old gate keyed on the *rows
    // display mode* (`midiRollRowLabelMode_ == 2`), which disabled the button on a real drum
    // kit whenever the editor sat in Piano rows (e.g. a restored workspace rows mode pinning
    // `userRowsModeOverride_`, or first open before the async drum-name probe).
    const bool isMidiOnly = resolveBoundTrackStatus().isMidiTrack;
    const bool drumClassified = instrumentTrackForClipBind_ != nullptr
                                && instrumentTrackForClipBind_->hasAnyEffectiveDrumLabels();
    const bool visible = midi_editor_toolbar::fitDrumsVisible(isMidiOnly, drumClassified);
    const bool enabled = midi_editor_toolbar::fitDrumsEnabled(
        visible, visible && computeUsefulDrumPitchRange().has_value());
    fitDrumsButton_.setEnabled(enabled);
    fitDrumsButton_.setTooltip(enabled ? juce::String("Fit editor to populated drum rows")
                                       : juce::String("No labeled or used drum rows to fit"));
    if (fitDrumsButton_.isVisible() != visible)
    {
        fitDrumsButton_.setVisible(visible);
        resized(); // visibility changes the group widths (hidden leaves no gap)
    }
}

std::optional<std::pair<int, int>> ExperimentalMidiEditorWindow::Body::computeUsefulDrumPitchRange() const
{
    const auto* rv = dynamic_cast<const ExperimentalPianoRollView*>(viewport_.getViewedComponent());
    if (rv == nullptr)
    {
        return std::nullopt;
    }
    const int pl = rv->pitchLow();
    const int ph = rv->pitchHigh();
    int lo = 128;
    int hi = -1;
    const auto extend = [&lo, &hi, pl, ph](const int n) {
        if (n >= pl && n <= ph)
        {
            lo = juce::jmin(lo, n);
            hi = juce::jmax(hi, n);
        }
    };
    if (instrumentTrackForClipBind_ != nullptr)
    {
        for (int n = pl; n <= ph; ++n)
        {
            const auto eff = instrumentTrackForClipBind_->getEffectiveDrumLabel(n);
            if (eff.has_value() && eff->first.isNotEmpty())
            {
                extend(n);
            }
        }
    }
    if (hi >= lo)
    {
        // Named drum rows exist: they alone define the fit. Clip notes outside the kit's named
        // rows are ignored here on purpose (they'd stretch the fit over rows with no drum sound).
        return std::make_pair(lo, hi);
    }
    const auto& ap = externalPattern_ != nullptr ? *externalPattern_ : pattern_;
    for (const auto& n : ap.timelineNotes)
    {
        extend(n.midiNote);
    }
    if (hi < lo)
    {
        return std::nullopt;
    }
    return std::make_pair(lo, hi);
}

void ExperimentalMidiEditorWindow::Body::applyFitDrums()
{
    auto* rv = dynamic_cast<ExperimentalPianoRollView*>(viewport_.getViewedComponent());
    const bool drumContext = !resolveBoundTrackStatus().isMidiTrack
                             && instrumentTrackForClipBind_ != nullptr
                             && instrumentTrackForClipBind_->hasAnyEffectiveDrumLabels();
    if (rv == nullptr || !drumContext)
    {
        ExperimentalMidiPatternPlayer::writeMidiEditorLogLine(
            "midi-editor: fit drum range unavailable reason=not-drum-instrument-context");
        return;
    }
    const auto range = computeUsefulDrumPitchRange();
    if (!range.has_value())
    {
        ExperimentalMidiPatternPlayer::writeMidiEditorLogLine(
            "midi-editor: fit drum range unavailable reason=no-named-or-used-rows");
        return;
    }
    const int lo = range->first;
    const int hi = range->second;
    const int rows = hi - lo + 1;

    // Target editor-window height so the grid shows exactly the useful rows (exact fit, no
    // padding). Uses the responsive toolbar's current height (one or two rows at this width).
    const int toolbarH = currentToolbarHeight();
    const int targetBodyH = toolbarH + rv->preferredComponentHeightForPitchRows(rows);
    int appliedHeight = -1;
    if (auto* win = dynamic_cast<juce::ResizableWindow*>(getTopLevelComponent()))
    {
        const auto wb = win->getBounds();
        const int deltaH = targetBodyH - getHeight();
        const auto* display = juce::Desktop::getInstance().getDisplays().getDisplayForRect(wb);
        const auto userArea = display != nullptr
                                  ? display->userArea
                                  : juce::Rectangle<int>(0, 0, 1920, 1080);
        auto nb = wb.withHeight(juce::jlimit(toolbarH, juce::jmax(toolbarH, userArea.getHeight()),
                                             wb.getHeight() + deltaH));
        // Keep x/y where possible; if the bottom would leave the work area, slide the window up.
        if (nb.getBottom() > userArea.getBottom())
        {
            nb.setY(juce::jmax(userArea.getY(), userArea.getBottom() - nb.getHeight()));
        }
        if (nb.getY() < userArea.getY())
        {
            nb.setY(userArea.getY());
        }
        win->setBounds(nb);
        appliedHeight = nb.getHeight();
    }
    // Window resize has already cascaded through Body::resized -> roll layout; now pin the top row.
    // If the screen limited the height, this still puts the useful range's top at the top of the grid.
    rv->restoreVerticalPitchScrollToPriorTopPitch(hi);

    ExperimentalMidiPatternPlayer::writeMidiEditorLogLine(
        "midi-editor: fit drum range applied minPitch=" + juce::String(lo) + " maxPitch=" + juce::String(hi)
        + " rows=" + juce::String(rows) + " targetHeight=" + juce::String(targetBodyH)
        + " appliedWindowHeight=" + juce::String(appliedHeight));
}

void ExperimentalMidiEditorWindow::Body::beginExportMidi()
{
    if (externalPattern_ == nullptr || boundTimelineClip_ == nullptr)
    {
        juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::WarningIcon,
                                               "Export MIDI",
                                               "Open this editor from a clip on the instrument track to export MIDI.");
        return;
    }

    launchMidiExportFileChooser();
}

void ExperimentalMidiEditorWindow::Body::launchMidiExportFileChooser()
{
    refreshTimelineSampleRateOnTrack();

    juce::File startDir = juce::File::getSpecialLocation(juce::File::userDocumentsDirectory);
    juce::String fileName =
        (boundTimelineClip_ != nullptr && boundTimelineClip_->name.isNotEmpty()) ? boundTimelineClip_->name
                                                                                : juce::String("MIDI clip");
    fileName = fileName.removeCharacters("\\/:*?\"<>|");
    if (fileName.trim().isEmpty())
    {
        fileName = "MIDI clip";
    }
    if (!fileName.endsWithIgnoreCase(".mid") && !fileName.endsWithIgnoreCase(".midi"))
    {
        fileName = fileName + ".mid";
    }

    midiExportChooser_ = std::make_unique<juce::FileChooser>(
        "Export MIDI", startDir.getChildFile(fileName), "*.mid;*.midi", true, false, this);

    const auto flags =
        juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles;

    const juce::Component::SafePointer<Body> safeThis(this);
    midiExportChooser_->launchAsync(flags, [safeThis](const juce::FileChooser& fc) {
        if (safeThis == nullptr)
        {
            return;
        }
        const juce::File file = fc.getResult();
        safeThis->midiExportChooser_.reset();

        if (file.getFullPathName().isEmpty())
        {
            return;
        }

        double sr = 48000.0;
        if (safeThis->deviceManagerForRoll_ != nullptr)
        {
            if (juce::AudioIODevice* d = safeThis->deviceManagerForRoll_->getCurrentAudioDevice())
            {
                const double r = d->getCurrentSampleRate();
                if (r > 0.0 && std::isfinite(r))
                {
                    sr = r;
                }
            }
        }

        if (safeThis->boundTimelineClip_ == nullptr)
        {
            return;
        }

        // Export channel contract (Stage C): the SOURCE track's MIDI Channel decides the written
        // channels — `Any (Preserve)` keeps native event channels, a fixed 1…16 writes the
        // effective channel the user hears. The roll resolves the bound (source) track by TrackId,
        // so a routed Midi row exports its own setting, never its destination's.
        int sourceTrackChannel = kTrackMidiOutputChannelAny;
        if (const auto* rv = dynamic_cast<const ExperimentalPianoRollView*>(
                safeThis->viewport_.getViewedComponent()))
        {
            sourceTrackChannel = rv->trackMidiOutputChannel();
        }

        const InstrumentMidiClipExportResult exportResult = exportInstrumentMidiClipToMidiFile(
            *safeThis->boundTimelineClip_, sourceTrackChannel, file, sr);
        if (!exportResult.ok)
        {
            juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::WarningIcon,
                                                   "MIDI export failed",
                                                   exportResult.errorMessage);
            return;
        }

        ExperimentalMidiPatternPlayer::writeMidiEditorLogLine(
            "midi-editor: export wrote path=\"" + file.getFullPathName() + "\" notes="
            + juce::String(exportResult.notesExported) + " ccEvents="
            + juce::String(exportResult.ccEventsExported) + " sourceTrackChannel="
            + midi_channel_diag::trackOutputChannelText(sourceTrackChannel));
    });
}

ExperimentalMidiEditorWindow::ExperimentalMidiEditorWindow(ExperimentalInstrumentHost& host)
    : DocumentWindow(midi_editor_text::buildWindowTitle({}),
                     juce::Desktop::getInstance().getDefaultLookAndFeel().findColour(
                         juce::ResizableWindow::backgroundColourId),
                     DocumentWindow::allButtons)
    , host_(host)
{
    setUsingNativeTitleBar(true);
    addKeyListener(this);
    setWantsKeyboardFocus(true);
    setContentOwned(new Body(host), true);
    if (auto* b = dynamic_cast<Body*>(getContentComponent()))
    {
        b->keepOnTopButton_.onClick = [this] {
            auto* body = dynamic_cast<Body*>(getContentComponent());
            if (body == nullptr)
            {
                return;
            }
            const bool on = body->keepOnTopButton_.getToggleState();
            keepOnTop_ = on;
            applyKeepOnTopOwnership();
            if (onKeepOnTopChangedByUser != nullptr)
            {
                onKeepOnTopChangedByUser(on);
            }
        };
    }
    setResizable(true, true);
    // No artificial minimum (Conny): the user may collapse the window until the grid disappears,
    // e.g. shrink-wrapping a small drum kit's rows with the velocity lane hidden. Layout code
    // (Body::resized, roll gridBounds/velocity clamps) already tolerates near-zero client areas,
    // and the OS enforces its own practical native-frame minimum.
    setResizeLimits(1, 1, 10000, 10000);
    centreWithSize(kInitialEditorWidth, kInitialEditorHeight);

    if (drum_name_diag::kDrumNamesDiag)
    {
        host_.setOnPluginPitchNamesCacheMayHaveChanged([this] { syncInstrumentStateFromHost(); });
    }
}

void ExperimentalMidiEditorWindow::setKeepOnTop(const bool on)
{
    keepOnTop_ = on;
    if (auto* b = dynamic_cast<Body*>(getContentComponent()))
    {
        b->keepOnTopButton_.setToggleState(on, juce::dontSendNotification);
    }
    applyKeepOnTopOwnership();
}

void ExperimentalMidiEditorWindow::setKeepOnTopOwnerProvider(std::function<juce::Component*()> provider)
{
    keepOnTopOwnerProvider_ = std::move(provider);
    applyKeepOnTopOwnership();
}

void ExperimentalMidiEditorWindow::applyKeepOnTopOwnership()
{
    juce::Component* owner = (keepOnTop_ && keepOnTopOwnerProvider_ != nullptr) ? keepOnTopOwnerProvider_() : nullptr;
    if (owner == this)
    {
        owner = nullptr;
    }
    (void)window_ownership::setOwner(*this, owner);
}

bool ExperimentalMidiEditorWindow::isKeptInFrontOfOwnerNatively()
{
    juce::Component* owner = keepOnTopOwnerProvider_ != nullptr ? keepOnTopOwnerProvider_() : nullptr;
    return owner != nullptr && window_ownership::ownerHandleOf(*this) != nullptr
           && window_ownership::ownerHandleOf(*this) == window_ownership::nativeHandleOf(*owner);
}

void ExperimentalMidiEditorWindow::addToDesktop(const int windowStyleFlags, void* nativeWindowToAttachTo)
{
    DocumentWindow::addToDesktop(windowStyleFlags, nativeWindowToAttachTo);
    applyKeepOnTopOwnership(); // a new native peer starts without the owner relation
}

void ExperimentalMidiEditorWindow::visibilityChanged()
{
    DocumentWindow::visibilityChanged();
    if (isVisible() && keepOnTop_)
    {
        applyKeepOnTopOwnership();
    }
}

juce::Button* ExperimentalMidiEditorWindow::keepOnTopButtonForTests()
{
    auto* b = dynamic_cast<Body*>(getContentComponent());
    return b != nullptr ? &b->keepOnTopButton_ : nullptr;
}

ExperimentalMidiEditorWindow::~ExperimentalMidiEditorWindow()
{
    host_.setOnPluginPitchNamesCacheMayHaveChanged({});
    removeKeyListener(this);
}

void ExperimentalMidiEditorWindow::closeButtonPressed()
{
    if (auto* b = dynamic_cast<Body*>(getContentComponent()))
    {
        b->snapshotOpenClipViewportFromRoll();
        // Closing must never leave audition notes sounding (a held preview's Mouse Up may have
        // been consumed by the close button itself).
        b->releaseAllAuditionPlayers();
    }
    setVisible(false);
}

void ExperimentalMidiEditorWindow::prepareInstrumentUnloadFromHost()
{
}

void ExperimentalMidiEditorWindow::activeWindowStatusChanged()
{
    DocumentWindow::activeWindowStatusChanged();
    if (isActiveWindow())
    {
        return;
    }
    // A deactivation can eat the Mouse Up of a held preview (Alt-Tab, popup steal). Release only
    // held previews; quick-click tails keep their scheduled Note Off.
    if (auto* b = dynamic_cast<Body*>(getContentComponent()))
    {
        b->releaseHeldAuditionPlayers();
        if (auto* rv = dynamic_cast<ExperimentalPianoRollView*>(b->viewport_.getViewedComponent()))
        {
            rv->endActiveAuditionGestureOnMouseUp();
        }
    }
}

void ExperimentalMidiEditorWindow::syncInstrumentStateFromHost()
{
    if (auto* b = dynamic_cast<Body*>(getContentComponent()))
    {
        b->syncInstrumentUiFromHost();
    }
}

void ExperimentalMidiEditorWindow::syncTimelineRulerFormatFromSession()
{
    if (auto* b = dynamic_cast<Body*>(getContentComponent()))
    {
        b->syncTimelineRulerFormatFromSession();
    }
}

void ExperimentalMidiEditorWindow::refreshArrangementSnapMirrorFromSession()
{
    if (auto* b = dynamic_cast<Body*>(getContentComponent()))
    {
        b->syncArrangementSnapUiFromSession();
    }
}

void ExperimentalMidiEditorWindow::setArrangementSnapToolbarSyncHandler(std::function<void()> fn)
{
    if (auto* b = dynamic_cast<Body*>(getContentComponent()))
    {
        b->setArrangementSnapToolbarSyncHandler(std::move(fn));
    }
}

void ExperimentalMidiEditorWindow::setOpenCohort(std::vector<CohortMemberBind> members)
{
    if (auto* b = dynamic_cast<Body*>(getContentComponent()))
    {
        b->setOpenCohort(std::move(members));
    }
}

void ExperimentalMidiEditorWindow::setActiveCohortMemberHandler(
    std::function<void(TrackId, InstrumentMidiClipId)> handler)
{
    if (auto* b = dynamic_cast<Body*>(getContentComponent()))
    {
        b->setActiveCohortMemberHandler(std::move(handler));
    }
}

void ExperimentalMidiEditorWindow::bindExternalPattern(ExperimentalMidiPattern* pattern,
                                                       InstrumentMidiClip* timelineClip,
                                                       InstrumentTrackController* instrumentTrackForClip,
                                                       Session* session,
                                                       Transport* transport,
                                                       juce::AudioDeviceManager* deviceManager,
                                                       const TimelineViewportModel* mainTimelineViewport,
                                                       const juce::String& boundTrackName)
{
    ExperimentalMidiPatternPlayer::writeMidiEditorLogLine(
        "midi-editor: bindExternalPattern begin patternPtr=" + ptrToLog(pattern) + " noteCount="
        + juce::String(pattern != nullptr ? (int)pattern->timelineNotes.size() : -1));

    if (auto* b = dynamic_cast<Body*>(getContentComponent()))
    {
        b->bindExternal(
            pattern, timelineClip, instrumentTrackForClip, session, transport, deviceManager, mainTimelineViewport);
    }

    setName(midi_editor_text::buildWindowTitle(pattern != nullptr ? boundTrackName : juce::String()));
}

void ExperimentalMidiEditorWindow::setWindowTitleProvider(std::function<juce::String()> provider)
{
    if (auto* b = dynamic_cast<Body*>(getContentComponent()))
    {
        b->windowTitleProvider_ = std::move(provider);
    }
}

void ExperimentalMidiEditorWindow::unbindExternalPattern()
{
    if (auto* b = dynamic_cast<Body*>(getContentComponent()))
    {
        b->unbindExternal();
        b->windowTitleProvider_ = {};
    }
    setName(midi_editor_text::buildWindowTitle({}));
}

void ExperimentalMidiEditorWindow::bindTransportCommands(ExperimentalMidiTransportCommands commands)
{
    if (auto* b = dynamic_cast<Body*>(getContentComponent()))
    {
        b->setTransportCommands(std::move(commands));
    }
}

void ExperimentalMidiEditorWindow::setInstrumentMusicalUndoUi(
    std::function<void(const juce::String&, std::function<bool()>)> onUndoableEdit,
    std::function<void()> onUndoShortcut,
    std::function<void()> onRedoShortcut)
{
    if (auto* b = dynamic_cast<Body*>(getContentComponent()))
    {
        b->setInstrumentMusicalUndoUi(std::move(onUndoableEdit),
                                      std::move(onUndoShortcut),
                                      std::move(onRedoShortcut));
    }
}

std::optional<std::uint64_t> ExperimentalMidiEditorWindow::getBoundInstrumentClipId() const noexcept
{
    if (auto* b = dynamic_cast<const Body*>(getContentComponent()))
    {
        return b->getBoundInstrumentClipId();
    }
    return std::nullopt;
}

void ExperimentalMidiEditorWindow::showSavingProjectToast()
{
    if (auto* b = dynamic_cast<Body*>(getContentComponent()))
    {
        b->showSavingProjectToast();
    }
}

bool ExperimentalMidiEditorWindow::keyPressed(const juce::KeyPress& key, juce::Component* originating)
{
    juce::ignoreUnused(originating);
    if (auto* b = dynamic_cast<Body*>(getContentComponent()))
    {
        return b->handleTopLevelShortcut(key);
    }
    return false;
}

void ExperimentalMidiEditorWindow::notifyExternalTransportSeek(const std::int64_t targetSample) noexcept
{
    if (auto* b = dynamic_cast<Body*>(getContentComponent()))
    {
        b->notifyExternalTransportSeek(targetSample);
    }
}

void ExperimentalMidiEditorWindow::snapshotOpenClipViewportFromRoll() noexcept
{
    if (auto* b = dynamic_cast<Body*>(getContentComponent()))
    {
        b->snapshotOpenClipViewportFromRoll();
    }
}

MidiEditorWorkspaceUiState ExperimentalMidiEditorWindow::captureWorkspaceUiState() const noexcept
{
    if (const auto* b = dynamic_cast<const Body*>(getContentComponent()))
    {
        return b->captureWorkspaceUiStateFromBody();
    }
    return {};
}

void ExperimentalMidiEditorWindow::applyWorkspaceUiState(const MidiEditorWorkspaceUiState& s) noexcept
{
    if (auto* b = dynamic_cast<Body*>(getContentComponent()))
    {
        b->applyWorkspaceUiStateToBody(s);
    }
}

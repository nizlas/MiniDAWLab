#include "instruments/InstrumentTrackController.h"

#include "diagnostics/ExperimentalPlaybackRoutingLog.h"
#include "diagnostics/ProjectLoadDiagnosticLog.h"
#include "domain/ProjectMusicalTime.h"
#include "domain/Session.h"
#include "domain/SessionSnapshot.h"
#include "plugins/ExperimentalInstrumentHost.h"
#include "plugins/InstrumentCatalog.h"
#include "plugins/Vst3ChildProcessScan.h"
#include "ui/experimental/ExperimentalMidiChannelDiagnostics.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <unordered_set>

#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_core/juce_core.h>

/// v19: DTO → in-memory CC points, clamped before the narrowing casts (a negative JSON value
/// must not wrap through uint8) and normalized (sorted, duplicate identities resolved
/// deterministically). Repairs touch ONLY the CC vector — notes are never affected — and are
/// reported to the project-load diagnostic log.
static void copyAndNormalizeCcPointsFromDto(const ProjectFileExperimentalInstrumentClipV1& cdto,
                                            InstrumentMidiClip& clip)
{
    clip.pattern.ccPoints.clear();
    for (const auto& cp : cdto.ccPoints)
    {
        MidiCcPoint p;
        p.startTick = cp.startTick;
        p.controller = (std::uint8_t)midi_cc::sanitizeController(cp.controller);
        p.value = (std::uint8_t)midi_cc::sanitizeValue(cp.value);
        p.channel = (std::uint8_t)midi_cc::sanitizeChannel(cp.channel);
        p.interpolationToNext = midi_cc::sanitizeInterpolation(cp.interpolationToNext);
        // Range flags feed the repair count via normalizePoints' clamp detection; the clamped
        // copy also keeps out-of-range source values from surviving as-is.
        if (cp.controller != (int)p.controller || cp.value != (int)p.value
            || cp.channel != (int)p.channel)
        {
            appendProjectLoadDiagnosticLine(
                juce::String("cc-load: clamped out-of-range CC point (clip id=")
                + juce::String((juce::int64)cdto.id) + ", controller=" + juce::String(cp.controller)
                + ", value=" + juce::String(cp.value) + ", channel=" + juce::String(cp.channel)
                + ")");
        }
        clip.pattern.ccPoints.push_back(p);
    }
    const int repaired = midi_cc::normalizePoints(clip.pattern.ccPoints);
    if (repaired > 0)
    {
        appendProjectLoadDiagnosticLine(
            juce::String("cc-load: normalized ") + juce::String(repaired)
            + " CC point(s) (dropped negative ticks / resolved duplicate identities) on clip id="
            + juce::String((juce::int64)cdto.id) + "; notes untouched");
    }
    // v24 pitch bend: same contract (clamp, normalize, diagnose; notes and CC untouched).
    clip.pattern.pitchBendPoints.clear();
    for (const auto& pp : cdto.pitchBendPoints)
    {
        MidiPitchBendPoint p;
        p.startTick = pp.startTick;
        p.value = midi_pb::sanitizeValue(pp.value);
        p.channel = (std::uint8_t)midi_pb::sanitizeChannel(pp.channel);
        clip.pattern.pitchBendPoints.push_back(p);
    }
    const int repairedPb = midi_pb::normalizePoints(clip.pattern.pitchBendPoints);
    if (repairedPb > 0)
    {
        appendProjectLoadDiagnosticLine(
            juce::String("pitchbend-load: normalized ") + juce::String(repairedPb)
            + " pitch-bend point(s) on clip id=" + juce::String((juce::int64)cdto.id)
            + "; notes and CC untouched");
    }
}

[[nodiscard]] static const ProjectFileExperimentalInstrumentTrackV1*
    selectedFirstEnabledSupportedExperimentalInstrumentPayload(
        const std::vector<ProjectFileExperimentalInstrumentTrackV1>& tracks) noexcept
{
    for (const auto& t : tracks)
    {
        if (!t.enabled)
        {
            continue;
        }
        if (t.instrumentKind == "GrooveAgentSE" || t.instrumentKind == "HALionSonic")
        {
            return &t;
        }
    }
    return nullptr;
}

[[nodiscard]] static TrackId resolveExperimentalInstrumentBindLaneId(
    Session* sessionMaybe,
    const TrackId dtoTrackField,
    const std::vector<ProjectFileTrackV1>* persistedSerializedTracksMaybe) noexcept
{
    std::shared_ptr<const SessionSnapshot> snap;
    if (sessionMaybe != nullptr)
    {
        snap = sessionMaybe->loadSessionSnapshotForAudioThread();
    }

    TrackId bindId = dtoTrackField;
    if (bindId == static_cast<TrackId>(0))
    {
        bindId = kInvalidTrackId;
    }

    if (snap != nullptr && bindId != kInvalidTrackId)
    {
        const int ixSnap = snap->findTrackIndexById(bindId);
        if (ixSnap < 0 || snap->getTrack(ixSnap).getKind() != TrackKind::Instrument)
        {
            bindId = kInvalidTrackId;
        }
    }

    if (bindId == kInvalidTrackId && snap != nullptr)
    {
        for (int ti = 0; ti < snap->getNumTracks(); ++ti)
        {
            const Track& tr = snap->getTrack(ti);
            if (tr.getKind() == TrackKind::Instrument)
            {
                bindId = tr.getId();
                juce::Logger::writeToLog(
                    "[InstrumentTrackController] Bound experimental payload to Instrument lane id="
                    + juce::String((juce::int64)bindId));
                break;
            }
        }
    }

    if (bindId == kInvalidTrackId && persistedSerializedTracksMaybe != nullptr)
    {
        const TrackId rawDto
            = (dtoTrackField == static_cast<TrackId>(0)) ? kInvalidTrackId : dtoTrackField;
        if (rawDto != kInvalidTrackId)
        {
            for (const auto& trDto : *persistedSerializedTracksMaybe)
            {
                if (trDto.kind.equalsIgnoreCase("instrument") && trDto.id == rawDto)
                {
                    bindId = trDto.id;
                    break;
                }
            }
        }
        if (bindId == kInvalidTrackId)
        {
            for (const auto& trDto : *persistedSerializedTracksMaybe)
            {
                if (trDto.kind.equalsIgnoreCase("instrument"))
                {
                    bindId = trDto.id;
                    break;
                }
            }
        }
    }

    return bindId;
}

TrackId InstrumentTrackController::resolveExperimentalInstrumentLaneIdFromProjectFields(
    Session* sessionNullable,
    const TrackId dtoTrackField,
    const std::vector<ProjectFileTrackV1>* persistedSerializedTracksMaybe) noexcept
{
    return resolveExperimentalInstrumentBindLaneId(sessionNullable, dtoTrackField, persistedSerializedTracksMaybe);
}

InstrumentTrackController::InstrumentTrackController(ExperimentalInstrumentHost* hostOrNull) noexcept
    : host_(hostOrNull)
{
    rtCcLastSentValue_.fill(-1); // -1 = "nothing delivered yet" (0 is a valid CC value)
    rtPitchBendLastSentValue_.fill(-1);
    publishRenderSnapshot();
}

bool InstrumentTrackController::computeInstrumentLoadedFromHost() const noexcept
{
    if (host_ == nullptr || !host_->hasInstrument())
    {
        return false;
    }
    if (experimentalInstrumentKind_ == "GenericVst3")
    {
        return true;
    }
    const juce::String n = host_->getInstrumentNameForUi();
    return n.containsIgnoreCase("Groove Agent") || n.containsIgnoreCase("GrooveAgent")
           || mini_daw::instrumentDisplayNameLooksLikeHalionSonic(n);
}

juce::String InstrumentTrackController::getLaneHeaderTitle() const
{
    // Display title comes from `Track::getName()` in the session snapshot (`InstrumentTimelineRowCoordinator`).
    return {};
}

juce::String InstrumentTrackController::getLaneHeaderSubtitle() const
{
    return {};
}

juce::String InstrumentTrackController::getLaneHeaderText() const
{
    const auto t = getLaneHeaderTitle();
    if (t.isEmpty())
    {
        return {};
    }
    return t + "\n" + getLaneHeaderSubtitle();
}

bool InstrumentTrackController::bootstrapGrooveAgentShellForSessionTrack(const TrackId sessionInstrumentTrackId) noexcept
{
    if (sessionInstrumentTrackId == kInvalidTrackId)
    {
        return false;
    }
    if (trackActive_ && experimentalDomainTrackId_ != sessionInstrumentTrackId)
    {
        return false;
    }
    if (session_ == nullptr)
    {
        return false;
    }
    if (const auto snap = session_->loadSessionSnapshotForAudioThread())
    {
        const int ix = snap->findTrackIndexById(sessionInstrumentTrackId);
        if (ix < 0 || snap->getTrack(ix).getKind() != TrackKind::Instrument)
        {
            return false;
        }
    }

    experimentalDomainTrackId_ = sessionInstrumentTrackId;

    trackActive_ = true;
    powerOn_ = true;
    muted_ = false;
    isActive_ = false;
    requiredKitName_ = "FiftySixDegreesModified";
    experimentalInstrumentKind_ = "GrooveAgentSE";
    pendingProjectGrooveAutoload_ = false;
    pendingProjectHalionSonicAutoload_ = false;
    pendingAdvisoryPluginBundlePath_.clear();
    pendingInstrumentKind_.clear();
    instrumentLoaded_ = computeInstrumentLoadedFromHost();

    publishRenderSnapshot();
    sendChangeMessage();
    return true;
}

bool InstrumentTrackController::bootstrapHalionSonicShellForSessionTrack(
    const TrackId sessionInstrumentTrackId) noexcept
{
    if (sessionInstrumentTrackId == kInvalidTrackId)
    {
        return false;
    }
    if (trackActive_ && experimentalDomainTrackId_ != sessionInstrumentTrackId)
    {
        return false;
    }
    if (session_ == nullptr)
    {
        return false;
    }
    if (const auto snap = session_->loadSessionSnapshotForAudioThread())
    {
        const int ix = snap->findTrackIndexById(sessionInstrumentTrackId);
        if (ix < 0 || snap->getTrack(ix).getKind() != TrackKind::Instrument)
        {
            return false;
        }
    }

    experimentalDomainTrackId_ = sessionInstrumentTrackId;

    trackActive_ = true;
    powerOn_ = true;
    muted_ = false;
    isActive_ = false;
    requiredKitName_.clear();
    experimentalInstrumentKind_ = "HALionSonic";
    pendingProjectGrooveAutoload_ = false;
    pendingProjectHalionSonicAutoload_ = false;
    pendingAdvisoryPluginBundlePath_.clear();
    pendingInstrumentKind_.clear();
    instrumentLoaded_ = computeInstrumentLoadedFromHost();

    publishRenderSnapshot();
    sendChangeMessage();
    return true;
}

bool InstrumentTrackController::bootstrapGenericCatalogInstrumentShellForSessionTrack(
    const TrackId sessionInstrumentTrackId) noexcept
{
    if (sessionInstrumentTrackId == kInvalidTrackId)
    {
        return false;
    }
    if (trackActive_ && experimentalDomainTrackId_ != sessionInstrumentTrackId)
    {
        return false;
    }
    if (session_ == nullptr)
    {
        return false;
    }
    if (const auto snap = session_->loadSessionSnapshotForAudioThread())
    {
        const int ix = snap->findTrackIndexById(sessionInstrumentTrackId);
        if (ix < 0 || snap->getTrack(ix).getKind() != TrackKind::Instrument)
        {
            return false;
        }
    }

    experimentalDomainTrackId_ = sessionInstrumentTrackId;

    trackActive_ = true;
    powerOn_ = true;
    muted_ = false;
    isActive_ = false;
    requiredKitName_.clear();
    experimentalInstrumentKind_ = "GenericVst3";
    pendingProjectGrooveAutoload_ = false;
    pendingProjectHalionSonicAutoload_ = false;
    if (!pendingProjectGenericVst3Autoload_)
    {
        pendingAdvisoryPluginBundlePath_.clear();
        pendingInstrumentKind_.clear();
    }
    instrumentLoaded_ = computeInstrumentLoadedFromHost();

    publishRenderSnapshot();
    sendChangeMessage();
    return true;
}

bool InstrumentTrackController::bootstrapMidiContentShellForSessionTrack(
    const TrackId sessionMidiTrackId) noexcept
{
    if (sessionMidiTrackId == kInvalidTrackId)
    {
        return false;
    }
    if (host_ != nullptr)
    {
        // MIDI content lanes must be plugin-less by construction; a hosted controller belongs to
        // exactly one Instrument row.
        jassert(false);
        return false;
    }
    if (trackActive_ && experimentalDomainTrackId_ != sessionMidiTrackId)
    {
        return false;
    }
    if (session_ == nullptr)
    {
        return false;
    }
    if (const auto snap = session_->loadSessionSnapshotForAudioThread())
    {
        const int ix = snap->findTrackIndexById(sessionMidiTrackId);
        if (ix < 0 || snap->getTrack(ix).getKind() != TrackKind::Midi)
        {
            return false;
        }
    }

    experimentalDomainTrackId_ = sessionMidiTrackId;

    trackActive_ = true;
    powerOn_ = true;
    muted_ = false;
    isActive_ = false;
    requiredKitName_.clear();
    experimentalInstrumentKind_ = "MidiContent";
    pendingProjectGrooveAutoload_ = false;
    pendingProjectHalionSonicAutoload_ = false;
    pendingProjectGenericVst3Autoload_ = false;
    pendingAdvisoryPluginBundlePath_.clear();
    pendingInstrumentKind_.clear();
    instrumentLoaded_ = false;

    publishRenderSnapshot();
    sendChangeMessage();
    return true;
}

bool InstrumentTrackController::tryAddGrooveAgentInstrumentTrackShell()
{
    if (session_ == nullptr)
    {
        return false;
    }
    if (trackActive_)
    {
        return false;
    }

    const std::optional<TrackId> newId = session_->appendExperimentalInstrumentShellTrack({});
    return newId.has_value() && bootstrapGrooveAgentShellForSessionTrack(*newId);
}

void InstrumentTrackController::syncShellWithHostState()
{
    if (!trackActive_)
    {
        return;
    }

    const bool now = computeInstrumentLoadedFromHost();
    if (now == instrumentLoaded_)
    {
        return;
    }

    instrumentLoaded_ = now;
    publishRenderSnapshot();
    sendChangeMessage();
}

InstrumentMidiClip* InstrumentTrackController::getClipById(const InstrumentMidiClipId id) noexcept
{
    for (auto& c : clips_)
    {
        if (c->id == id)
        {
            return c.get();
        }
    }
    return nullptr;
}

const InstrumentMidiClip* InstrumentTrackController::getClipById(const InstrumentMidiClipId id) const noexcept
{
    for (const auto& c : clips_)
    {
        if (c->id == id)
        {
            return c.get();
        }
    }
    return nullptr;
}

InstrumentMidiClipId InstrumentTrackController::getSelectedClipId() const noexcept
{
    return selectedClipIds_.empty() ? InstrumentMidiClipId{ 0 } : selectedClipIds_.back();
}

bool InstrumentTrackController::isClipSelected(const InstrumentMidiClipId id) const noexcept
{
    if (id == 0)
    {
        return false;
    }
    return std::find(selectedClipIds_.begin(), selectedClipIds_.end(), id) != selectedClipIds_.end();
}

void InstrumentTrackController::clearClipSelection() noexcept
{
    if (selectedClipIds_.empty())
    {
        return;
    }
    selectedClipIds_.clear();
    sendChangeMessage();
}

void InstrumentTrackController::setSelectedClipIdsExclusive(const InstrumentMidiClipId activeClipId) noexcept
{
    if (activeClipId == 0)
    {
        clearClipSelection();
        return;
    }
    if (selectedClipIds_.size() == 1 && selectedClipIds_.front() == activeClipId)
    {
        return;
    }
    selectedClipIds_.clear();
    selectedClipIds_.push_back(activeClipId);
    sendChangeMessage();
}

void InstrumentTrackController::addClipToSelection(const InstrumentMidiClipId id) noexcept
{
    if (id == 0)
    {
        return;
    }
    const auto it = std::find(selectedClipIds_.begin(), selectedClipIds_.end(), id);
    if (it == selectedClipIds_.end())
    {
        selectedClipIds_.push_back(id);
        sendChangeMessage();
        return;
    }
    if (it != selectedClipIds_.end() - 1)
    {
        selectedClipIds_.erase(it);
        selectedClipIds_.push_back(id);
        sendChangeMessage();
    }
}

void InstrumentTrackController::toggleClipSelection(const InstrumentMidiClipId id) noexcept
{
    if (id == 0)
    {
        return;
    }
    const auto it = std::find(selectedClipIds_.begin(), selectedClipIds_.end(), id);
    if (it != selectedClipIds_.end())
    {
        selectedClipIds_.erase(it);
        sendChangeMessage();
        return;
    }
    selectedClipIds_.push_back(id);
    sendChangeMessage();
}

void InstrumentTrackController::setActiveSelectedClipId(const InstrumentMidiClipId id) noexcept
{
    if (id == 0)
    {
        return;
    }
    const auto it = std::find(selectedClipIds_.begin(), selectedClipIds_.end(), id);
    jassert(it != selectedClipIds_.end());
    if (it == selectedClipIds_.end())
    {
        return;
    }
    if (it != selectedClipIds_.end() - 1)
    {
        selectedClipIds_.erase(it);
        selectedClipIds_.push_back(id);
        sendChangeMessage();
    }
}

void InstrumentTrackController::setSelectedClipId(const InstrumentMidiClipId id) noexcept
{
    setSelectedClipIdsExclusive(id);
}

void InstrumentTrackController::pruneInstrumentMidiClipSelectionToExistingClips() noexcept
{
    selectedClipIds_.erase(
        std::remove_if(
            selectedClipIds_.begin(),
            selectedClipIds_.end(),
            [this](const InstrumentMidiClipId cid) { return getClipById(cid) == nullptr; }),
        selectedClipIds_.end());
}

InstrumentMidiClip* InstrumentTrackController::findClipAtLaneFraction(const float t) noexcept
{
    const float clamped = juce::jlimit(0.f, 1.f, t);
    for (auto& c : clips_)
    {
        const float s = (float)c->laneStartFractionPermille / 1000.f;
        const float e = (float)c->laneEndFractionPermille / 1000.f;
        if (clamped >= s && clamped <= e)
        {
            return c.get();
        }
    }
    return nullptr;
}

void InstrumentTrackController::setPowerOn(const bool on) noexcept
{
    if (powerOn_ == on)
    {
        return;
    }
    powerOn_ = on;
    if (session_ != nullptr && experimentalDomainTrackId_ != kInvalidTrackId)
    {
        session_->setTrackOff(experimentalDomainTrackId_, !on);
    }
    publishRenderSnapshot();
    sendChangeMessage();
}

void InstrumentTrackController::syncPowerMirrorFromSession() noexcept
{
    if (session_ == nullptr || experimentalDomainTrackId_ == kInvalidTrackId)
    {
        return;
    }
    const auto snap = session_->loadSessionSnapshotForAudioThread();
    const int ix = snap != nullptr ? snap->findTrackIndexById(experimentalDomainTrackId_) : -1;
    if (ix < 0)
    {
        return;
    }
    const bool on = !snap->getTrack(ix).isTrackOff();
    if (on == powerOn_)
    {
        return;
    }
    powerOn_ = on;
    publishRenderSnapshot();
    sendChangeMessage();
}

bool InstrumentTrackController::captureRetainedPrimaryRowForUnload()
{
    if (host_ == nullptr || !host_->hasInstrument())
    {
        return false;
    }
    const ProjectFileExperimentalInstrumentTrackV1 block = buildExperimentalInstrumentProjectBlock();
    if (!block.pluginWasLoadedOnSave || block.pluginStateBase64.isEmpty())
    {
        juce::Logger::writeToLog("[experimental-instrument] Off: state capture empty for track "
                                 + juce::String((juce::int64)experimentalDomainTrackId_)
                                 + "; the instrument stays loaded");
        return false;
    }
    // Only the plug-in fields matter; clips and every other field come from the live controller.
    ProjectFileExperimentalInstrumentTrackV1 r;
    r.instrumentKind = block.instrumentKind;
    r.pluginBundlePath = block.pluginBundlePath;
    r.pluginWasLoadedOnSave = true;
    r.pluginStateBase64 = block.pluginStateBase64;
    r.hasGenericVst3Descriptor = block.hasGenericVst3Descriptor;
    r.genericVst3Descriptor = block.genericVst3Descriptor;
    r.pluginVersion = block.pluginVersion;
    r.hasProxy = block.hasProxy;
    r.proxy = block.proxy;
    retainedPrimaryRow_ = std::move(r);
    return true;
}

bool InstrumentTrackController::retainedPrimaryRowNeedsLoad() const noexcept
{
    if (!retainedPrimaryRow_.has_value())
    {
        return false;
    }
    const auto& r = *retainedPrimaryRow_;
    if (r.instrumentKind == "GenericVst3")
    {
        return r.hasGenericVst3Descriptor || r.pluginWasLoadedOnSave || r.pluginBundlePath.isNotEmpty();
    }
    return (r.instrumentKind == "GrooveAgentSE" || r.instrumentKind == "HALionSonic") && r.pluginWasLoadedOnSave;
}

bool InstrumentTrackController::deferPendingAutoloadWhileOff()
{
    if (loadWhileOff_ || session_ == nullptr || experimentalDomainTrackId_ == kInvalidTrackId)
    {
        return false;
    }
    const auto snap = session_->loadSessionSnapshotForAudioThread();
    const int ix = snap != nullptr ? snap->findTrackIndexById(experimentalDomainTrackId_) : -1;
    if (ix < 0 || !snap->getTrack(ix).isTrackOff())
    {
        return false;
    }
    const bool anyPending = pendingProjectGrooveAutoload_ || pendingProjectHalionSonicAutoload_
                            || pendingProjectGenericVst3Autoload_;
    if (anyPending)
    {
        ProjectFileExperimentalInstrumentTrackV1 r;
        r.instrumentKind = pendingInstrumentKind_.isNotEmpty() ? pendingInstrumentKind_ : experimentalInstrumentKind_;
        r.pluginBundlePath = pendingAdvisoryPluginBundlePath_;
        r.pluginWasLoadedOnSave = pendingPluginWasLoadedOnSave_;
        r.pluginStateBase64 = pendingPluginStateBase64_;
        r.hasGenericVst3Descriptor = pendingGenericVst3DescriptorValid_;
        r.genericVst3Descriptor = pendingGenericVst3Descriptor_;
        r.pluginVersion = persistedPluginVersion_;
        r.hasProxy = hasProxyMetadata_;
        r.proxy = proxyMetadata_;
        retainedPrimaryRow_ = std::move(r);
        appendProjectLoadDiagnosticLine("load: instrument kept unloaded (track Off) trackId="
                                        + juce::String((juce::int64)experimentalDomainTrackId_)
                                        + " kind=" + retainedPrimaryRow_->instrumentKind);
    }
    pendingProjectGrooveAutoload_ = false;
    pendingProjectHalionSonicAutoload_ = false;
    pendingProjectGenericVst3Autoload_ = false;
    pendingGenericVst3DescriptorValid_ = false;
    pendingPluginStateBase64_.clear();
    syncShellWithHostState();
    return true;
}

bool InstrumentTrackController::reloadPrimaryFromRetainedRow(ExperimentalInstrumentHost& host,
                                                            juce::String& outWarning)
{
    outWarning.clear();
    if (!retainedPrimaryRowNeedsLoad())
    {
        retainedPrimaryRow_.reset();
        return host.hasInstrument();
    }
    const ProjectFileExperimentalInstrumentTrackV1 r = *retainedPrimaryRow_;
    pendingInstrumentKind_ = r.instrumentKind;
    pendingAdvisoryPluginBundlePath_ = r.pluginBundlePath;
    pendingPluginStateBase64_ = r.pluginStateBase64;
    pendingPluginWasLoadedOnSave_ = r.pluginWasLoadedOnSave;
    pendingProjectGrooveAutoload_ = r.pluginWasLoadedOnSave && r.instrumentKind == "GrooveAgentSE";
    pendingProjectHalionSonicAutoload_ = r.pluginWasLoadedOnSave && r.instrumentKind == "HALionSonic";
    pendingGenericVst3Descriptor_ = r.genericVst3Descriptor;
    pendingGenericVst3DescriptorValid_ = r.hasGenericVst3Descriptor;
    pendingProjectGenericVst3Autoload_ = r.instrumentKind == "GenericVst3"
                                         && (r.hasGenericVst3Descriptor || r.pluginWasLoadedOnSave
                                             || r.pluginBundlePath.isNotEmpty());
    loadWhileOff_ = true;
    if (r.instrumentKind == "GenericVst3")
    {
        runPendingGenericVst3ProjectAutoload(host, outWarning);
    }
    else if (r.instrumentKind == "HALionSonic")
    {
        runPendingHalionSonicProjectAutoload(host, outWarning);
    }
    else
    {
        runPendingGrooveAgentProjectAutoload(host, outWarning);
    }
    loadWhileOff_ = false;
    if (host.hasInstrument())
    {
        retainedPrimaryRow_.reset();
        return true;
    }
    if (outWarning.isEmpty())
    {
        outWarning = "The instrument could not be loaded.";
    }
    return false;
}

void InstrumentTrackController::refreshMidiOutputChannelFromSession()
{
    // Notes already sounding keep the channel they started on; their note-offs are queued with that
    // same channel in `rtPendingOffs_`, so a channel change mid-note cannot strand them.
    publishRenderSnapshot();
    sendChangeMessage();
}

void InstrumentTrackController::setMuted(const bool muted) noexcept
{
    if (muted_ == muted)
    {
        return;
    }
    // SOLO LOCK (spec §2): `Session::setTrackMuted` refuses while Solo is active; refuse here too
    // so this controller's mirrored flag (baked into `playbackEnabled`) can never diverge from the
    // stored Track flag. Project load/undo restore `muted_` directly, never through this command.
    if (session_ != nullptr && session_->isMuteChangeLockedBySolo())
    {
        return;
    }
    muted_ = muted;
    if (session_ != nullptr && experimentalDomainTrackId_ != kInvalidTrackId)
    {
        session_->setTrackMuted(experimentalDomainTrackId_, muted);
    }
    publishRenderSnapshot();
    sendChangeMessage();
}

void InstrumentTrackController::setActive(const bool active) noexcept
{
    if (isActive_ == active)
    {
        return;
    }
    isActive_ = active;
    sendChangeMessage();
}

void InstrumentTrackController::setRequiredKitName(juce::String name) noexcept
{
    requiredKitName_ = std::move(name);
}

int InstrumentTrackController::pluginNoteNameQueryChannel(const InstrumentMidiClip* contextClip) const noexcept
{
    const InstrumentMidiClip* clip = contextClip;
    if (clip == nullptr)
    {
        const InstrumentMidiClipId active = getSelectedClipId();
        if (active != 0)
        {
            clip = getClipById(active);
        }
    }
    if (clip != nullptr && !clip->pattern.timelineNotes.empty())
    {
        int ch = -1;
        for (const auto& tn : clip->pattern.timelineNotes)
        {
            const int cn = juce::jlimit(1, 16, (int)tn.channel);
            if (ch < 0)
            {
                ch = cn;
            }
            else if (ch != cn)
            {
                ch = -2;
                break;
            }
        }
        if (ch >= 1 && ch <= 16)
        {
            return ch;
        }
    }
    return 10;
}

juce::String InstrumentTrackController::getDrumNoteUserOverride(const int midiNote) const noexcept
{
    if (midiNote < 0 || midiNote > 127)
    {
        return {};
    }
    const auto it = drumLabels_.find(midiNote);
    if (it == drumLabels_.end())
    {
        return {};
    }
    return it->second.manual;
}

void InstrumentTrackController::setDrumNoteUserOverride(const int midiNote, juce::String displayName) noexcept
{
    setDrumLabelManual(midiNote, std::move(displayName));
}

void InstrumentTrackController::setDrumLabelManual(const int midiNote, juce::String name) noexcept
{
    if (midiNote < 0 || midiNote > 127)
    {
        return;
    }
    name = name.trim();

    DrumLabelLayers& layers = drumLabels_[midiNote]; // inserts empty layers when first touched

    if (name.isEmpty())
    {
        if (layers.manual.isEmpty())
        {
            return;
        }
        layers.manual.clear();
        pruneDrumLabelLayersIfUnused(midiNote);
        sendChangeMessage();
        return;
    }

    if (layers.manual == name)
    {
        return;
    }
    layers.manual = std::move(name);
    sendChangeMessage();
}

void InstrumentTrackController::mergeAutoPluginDrumLabels(const std::map<int, juce::String>& discovered,
                                                           const juce::String& pluginIdentifier)
{
    juce::ignoreUnused(pluginIdentifier);
    bool anyChanged = false;
    for (const auto& kv : discovered)
    {
        const int note = kv.first;
        if (note < 0 || note > 127)
        {
            continue;
        }
        const juce::String trimmed = kv.second.trim();
        if (trimmed.isEmpty())
        {
            continue;
        }

        DrumLabelLayers& layers = drumLabels_[note];

        // Manual edits always win until cleared.
        if (layers.manual.isNotEmpty())
        {
            continue;
        }

        if (layers.autoPlugin == trimmed)
        {
            continue;
        }
        layers.autoPlugin = trimmed;
        anyChanged = true;
    }

    if (anyChanged)
    {
        sendChangeMessage();
    }
}

std::optional<std::pair<juce::String, DrumLabelSource>> InstrumentTrackController::getEffectiveDrumLabel(
    const int midiNote) const
{
    if (midiNote < 0 || midiNote > 127)
    {
        return std::nullopt;
    }
    const auto it = drumLabels_.find(midiNote);
    if (it == drumLabels_.end())
    {
        return std::nullopt;
    }
    const DrumLabelLayers& layer = it->second;
    if (layer.manual.isNotEmpty())
    {
        return std::make_pair(layer.manual, DrumLabelSource::manual);
    }
    if (layer.autoPlugin.isNotEmpty())
    {
        return std::make_pair(layer.autoPlugin, DrumLabelSource::autoPlugin);
    }
    return std::nullopt;
}

bool InstrumentTrackController::hasAnyEffectiveDrumLabels() const noexcept
{
    for (const auto& kv : drumLabels_)
    {
        if (kv.second.manual.isNotEmpty() || kv.second.autoPlugin.isNotEmpty())
        {
            return true;
        }
    }
    return false;
}

void InstrumentTrackController::requestPluginDrumNameProbeIfUnlabeled() noexcept
{
    if (host_ == nullptr || hasAnyEffectiveDrumLabels() || !host_->hasInstrument())
    {
        return;
    }
    const std::uint32_t now = juce::Time::getMillisecondCounter();
    if (lastDrumNameProbeRequestMs_ != 0 && (now - lastDrumNameProbeRequestMs_) < 2000u)
    {
        return;
    }
    lastDrumNameProbeRequestMs_ = now;
    host_->requestDeferredPluginDrumNameHarvest();
}

void InstrumentTrackController::pruneDrumLabelLayersIfUnused(const int midiNote) noexcept
{
    const auto it = drumLabels_.find(midiNote);
    if (it == drumLabels_.end())
    {
        return;
    }
    if (it->second.manual.isEmpty() && it->second.autoPlugin.isEmpty())
    {
        drumLabels_.erase(it);
    }
}

void InstrumentTrackController::clearExperimentalInstrumentStateForProjectLoad()
{
    trackActive_ = false;
    clips_.clear();
    nextClipId_ = 1;
    selectedClipIds_.clear();
    powerOn_ = true;
    muted_ = false;
    isActive_ = false;
    instrumentLoaded_ = false;
    requiredKitName_.clear();
    pendingProjectGrooveAutoload_ = false;
    pendingProjectHalionSonicAutoload_ = false;
    pendingProjectGenericVst3Autoload_ = false;
    pendingGenericVst3DescriptorValid_ = false;
    pendingGenericVst3Descriptor_ = {};
    pendingAdvisoryPluginBundlePath_.clear();
    pendingInstrumentKind_.clear();
    experimentalInstrumentKind_.clear();
    pendingPluginStateBase64_.clear();
    pendingPluginWasLoadedOnSave_ = false;
    retainedPrimaryRow_.reset();
    drumLabels_.clear();
    experimentalDomainTrackId_ = kInvalidTrackId;
    persistedPluginVersion_.clear();
    persistedGenericVst3DescriptorValid_ = false;
    persistedGenericVst3Descriptor_ = {};
    persistedPrimaryBundlePath_.clear();
    persistedPrimaryStateBase64_.clear();
    hasProxyMetadata_ = false;
    proxyMetadata_ = {};
    proxyUpdateMode_ = "manual";
    hasSecondary_ = false;
    secondaryDescriptor_ = {};
    secondaryPluginBundlePath_.clear();
    secondaryPluginStateBase64_.clear();
    secondaryForcedMidiChannel_ = 0;
    // Project replacement: the incoming file's blob has no proven association yet (the
    // load-restore path re-initializes the record when the restore succeeds).
    savedPrimaryBlob_.invalidate();
    publishRenderSnapshot();
}

ProjectFileExperimentalInstrumentTrackV1 InstrumentTrackController::buildExperimentalInstrumentProjectBlock() const
{
    ProjectFileExperimentalInstrumentTrackV1 dto;
    if (!trackActive_)
    {
        return dto;
    }
    dto.enabled = true;
    dto.trackId = experimentalDomainTrackId_;
    juce::String kind = experimentalInstrumentKind_;
    if (kind.isEmpty())
    {
        kind = (host_ == nullptr) ? "MidiContent" : "GrooveAgentSE";
    }
    dto.instrumentKind = kind;
    // P1 first-generation pairing (§12.3/§18.4): read the semantic revision BEFORE any state
    // capture below. If the plugin bumps concurrently (audio-thread notification) between this
    // read and the capture, the recorded value is strictly older than the blob's true state, so
    // a later equality proof can only FAIL (safe refusal) — it can never forge pairing for a
    // blob that no longer matches. The candidate becomes authoritative only when the
    // coordinator confirms the full user Save reached disk (`noteMainProjectSavePersisted`).
    const std::uint64_t revisionReadBeforeStateCapture
        = (host_ != nullptr && host_->hasInstrument()) ? host_->getPrimarySemanticRevision() : 0;
    // True only when the DTO's state blob is a fresh live capture from the loaded plugin (not the
    // retained loaded-from-project fallback below) — pairing evidence must never be recorded for
    // a blob the live plugin did not produce in this build.
    bool primaryStateIsLiveCapture = false;
    if (kind == "GenericVst3" && host_ != nullptr)
    {
        dto.requiredKitName.clear();
        dto.pluginBundlePath = host_->getLastLoadedVst3OriginalPath();
        dto.pluginWasLoadedOnSave = host_->hasInstrument();
        dto.hasGenericVst3Descriptor = false;
        dto.genericVst3Descriptor = {};
        if (session_ != nullptr && experimentalDomainTrackId_ != kInvalidTrackId)
        {
            if (const auto snap = session_->loadSessionSnapshotForAudioThread())
            {
                const int ix = snap->findTrackIndexById(experimentalDomainTrackId_);
                if (ix >= 0)
                {
                    dto.name = snap->getTrack(ix).getName();
                }
            }
        }
        if (dto.name.isEmpty() && host_->hasInstrument())
        {
            dto.name = host_->getInstrumentNameForUi();
        }
        juce::PluginDescription pd;
        if (host_->getLastLoadedPluginDescription(pd))
        {
            dto.hasGenericVst3Descriptor = true;
            mini_daw::fillProjectGenericVst3DescriptorFromPluginDescription(dto.genericVst3Descriptor, pd);
            // v20 (F1v, steering §9.3): fresh version identity from the live loaded plugin. When
            // the plugin is not loaded at save, the loaded-from-project value below survives.
            if (pd.version.isNotEmpty())
            {
                dto.pluginVersion = pd.version;
            }
        }
        const bool stateCaptureAttempted = dto.pluginWasLoadedOnSave;
        juce::String stateCaptureFailure;
        if (stateCaptureAttempted)
        {
            dto.pluginStateBase64 = host_->getCurrentInstrumentStateBase64();
            if (dto.pluginStateBase64.isEmpty())
            {
                stateCaptureFailure = "getStateInformation returned empty or zero bytes";
            }
        }
        // Missing-Primary preservation (steering §12): everything above came from the LIVE host,
        // which knows nothing exactly when the Primary is unavailable on this machine (failed
        // project autoload) or its state capture failed. Fall back per-field to the retained
        // loaded-from-project copies so an unavailable host never replaces valid saved Primary
        // identity/state with empty runtime values — the A→B→A collaboration round-trip. A loaded
        // plugin still wins every field it actually provided; Secondary data is never consulted.
        const bool liveStateCaptureNonEmpty = dto.pluginStateBase64.isNotEmpty();
        juce::String retainedFallbackFields;
        if (!dto.hasGenericVst3Descriptor && persistedGenericVst3DescriptorValid_)
        {
            dto.hasGenericVst3Descriptor = true;
            dto.genericVst3Descriptor = persistedGenericVst3Descriptor_;
            retainedFallbackFields << "descriptor ";
        }
        if (dto.pluginBundlePath.isEmpty() && persistedPrimaryBundlePath_.isNotEmpty())
        {
            dto.pluginBundlePath = persistedPrimaryBundlePath_;
            retainedFallbackFields << "bundlePath ";
        }
        if (dto.pluginStateBase64.isEmpty() && persistedPrimaryStateBase64_.isNotEmpty())
        {
            dto.pluginStateBase64 = persistedPrimaryStateBase64_;
            retainedFallbackFields << "stateBlob ";
        }
        primaryStateIsLiveCapture = liveStateCaptureNonEmpty;
        if (retainedFallbackFields.isNotEmpty())
        {
            appendProjectSaveDiagnosticLine(
                "save: GenericVst3 retained-Primary fallback trackId=" + juce::String((juce::int64)dto.trackId)
                + " fields=[ " + retainedFallbackFields + "] (plugin unavailable or capture empty; "
                + "loaded-from-project values preserved instead of empty runtime values)");
        }
        else if (dto.pluginWasLoadedOnSave && dto.hasGenericVst3Descriptor && liveStateCaptureNonEmpty)
        {
            // Fully live capture: refresh the retained copies so they always hold the last
            // known-good Primary data for later saves in this same session.
            persistedGenericVst3DescriptorValid_ = true;
            persistedGenericVst3Descriptor_ = dto.genericVst3Descriptor;
            persistedPrimaryBundlePath_ = dto.pluginBundlePath;
            persistedPrimaryStateBase64_ = dto.pluginStateBase64;
        }
        appendProjectSaveDiagnosticLine(
            "save: GenericVst3 controller trackId=" + juce::String((juce::int64)dto.trackId) + " name=\""
            + dto.name + "\" hostHasInstrument=" + juce::String(host_->hasInstrument() ? "yes" : "no")
            + " instrumentLoaded=" + juce::String(instrumentLoaded_ ? "yes" : "no") + " pluginWasLoadedOnSave="
            + juce::String(dto.pluginWasLoadedOnSave ? "yes" : "no") + " hasDescriptor="
            + juce::String(dto.hasGenericVst3Descriptor ? "yes" : "no") + " bundlePath=\""
            + dto.pluginBundlePath + "\" stateCaptureAttempted="
            + juce::String(stateCaptureAttempted ? "yes" : "no") + " stateBase64Len="
            + juce::String(dto.pluginStateBase64.length()));
        if (stateCaptureFailure.isNotEmpty())
        {
            appendProjectSaveDiagnosticLine(
                "save: GenericVst3 state capture failed trackId=" + juce::String((juce::int64)dto.trackId)
                + " reason=\"" + stateCaptureFailure + "\"");
        }
        else if (dto.pluginStateBase64.isNotEmpty())
        {
            juce::MemoryOutputStream mos;
            if (juce::Base64::convertFromBase64(mos, dto.pluginStateBase64))
            {
                appendProjectSaveDiagnosticLine(
                    "save: GenericVst3 state capture ok trackId=" + juce::String((juce::int64)dto.trackId)
                    + " stateBytes=" + juce::String((juce::int64)mos.getDataSize()) + " base64Len="
                    + juce::String(dto.pluginStateBase64.length()));
            }
        }
        if (dto.hasGenericVst3Descriptor)
        {
            appendProjectSaveDiagnosticLine(
                "save: GenericVst3 descriptor name=\"" + dto.genericVst3Descriptor.name + "\" manufacturer=\""
                + dto.genericVst3Descriptor.manufacturerName + "\" uniqueId="
                + juce::String(dto.genericVst3Descriptor.uniqueId) + " isInstrument="
                + juce::String(dto.genericVst3Descriptor.isInstrument ? "yes" : "no") + " fileOrIdentifier=\""
                + dto.genericVst3Descriptor.fileOrIdentifier + "\"");
        }
    }
    else if (kind == "HALionSonic")
    {
        dto.name.clear();
        dto.requiredKitName = requiredKitName_;
    }
    else if (kind == "MidiContent")
    {
        // Plugin-less MIDI content lane: clips + power/mute only; every plugin field stays empty.
        dto.name.clear();
        dto.requiredKitName.clear();
    }
    else
    {
        dto.name = "Groove Agent SE";
        dto.requiredKitName
            = requiredKitName_.isNotEmpty() ? requiredKitName_ : juce::String("FiftySixDegreesModified");
    }
    if (host_ != nullptr)
    {
        // GenericVst3 already resolved its bundle path above (live value plus the retained
        // loaded-from-project fallback) — re-reading the live host here would clobber the
        // fallback with an empty string exactly when the Primary is unavailable.
        if (kind != "GenericVst3")
        {
            dto.pluginBundlePath = host_->getLastLoadedVst3OriginalPath();
        }
        dto.pluginWasLoadedOnSave = host_->hasInstrument();
        if (kind != "GenericVst3" && dto.pluginWasLoadedOnSave)
        {
            dto.pluginStateBase64 = host_->getCurrentInstrumentStateBase64();
        }
    }
    dto.powerOn = powerOn_;
    dto.muted = muted_;
    // v20 proxy/identity round-trip (P1B): loaded values persist unchanged; the live plugin
    // version above (GenericVst3 with a loaded instrument) already took precedence when present.
    if (dto.pluginVersion.isEmpty())
    {
        dto.pluginVersion = persistedPluginVersion_;
    }
    // P1 first-generation pairing: a live blob was captured into this DTO — remember the
    // revision read together with it as the pairing candidate (promoted only after the
    // coordinator confirms a successful full user Save; autosave/undo builds never promote).
    // For GenericVst3 the blob must additionally be a fresh live capture: the retained
    // loaded-from-project fallback above can place a nonempty blob in the DTO while the live
    // plugin produced nothing this build (unavailable or capture failure) — recording pairing
    // evidence for such a blob could forge a revision match it never had.
    const bool liveBlobCapturedThisBuild
        = host_ != nullptr && host_->hasInstrument() && dto.pluginStateBase64.isNotEmpty()
          && (kind != "GenericVst3" || primaryStateIsLiveCapture);
    if (liveBlobCapturedThisBuild)
    {
        savedPrimaryBlob_.recordCandidateFromBlobCapture(revisionReadBeforeStateCapture);
    }
    dto.hasProxy = hasProxyMetadata_;
    if (hasProxyMetadata_)
    {
        // P1G save pairing (§12.3 "persisted save-pairing"): when the Primary is loaded at
        // save time, stamp its live semantic revision next to the generation. If it equals
        // `primaryStateRevisionAtPublish`, the plugin state blob saved in this same file is by
        // construction the state the generation rendered — a later missing-Primary load may
        // then treat the state component as current. Without a live Primary the loaded stamp
        // persists unchanged (a portable resave never destroys pairing evidence). Cache
        // metadata only: no musical undo entry, no track-state rewrite. The stamp reuses the
        // exact revision read alongside the captured blob (not a second, later read) so the
        // stamp and the blob it describes can never straddle a concurrent bump.
        dto.proxy = proxyMetadata_;
        if (liveBlobCapturedThisBuild)
        {
            dto.proxy.primaryStateRevisionAtSave = (std::int64_t)revisionReadBeforeStateCapture;
        }
    }
    // Track Off: the Primary is unloaded, so the fields above came from an empty host. Write the
    // plug-in exactly as it was when it was unloaded (or as the project saved it, for a row that
    // was loaded Off). A later live capture replaces the retained row.
    if (retainedPrimaryRow_.has_value() && (host_ == nullptr || !host_->hasInstrument()))
    {
        const ProjectFileExperimentalInstrumentTrackV1& r = *retainedPrimaryRow_;
        dto.pluginBundlePath = r.pluginBundlePath;
        dto.pluginWasLoadedOnSave = r.pluginWasLoadedOnSave;
        dto.pluginStateBase64 = r.pluginStateBase64;
        dto.hasGenericVst3Descriptor = r.hasGenericVst3Descriptor;
        dto.genericVst3Descriptor = r.genericVst3Descriptor;
        if (r.pluginVersion.isNotEmpty())
        {
            dto.pluginVersion = r.pluginVersion;
        }
        if (dto.hasProxy && r.hasProxy)
        {
            dto.proxy.primaryStateRevisionAtSave = r.proxy.primaryStateRevisionAtSave;
        }
    }
    dto.proxyUpdateMode = proxyUpdateMode_;
    // v21 Secondary round-trip (P2): fully independent of every Primary field above. When the
    // Secondary instance is loaded right now, capture its fresh state (same Save boundary as the
    // Primary blob); otherwise the persisted blob survives unchanged — an unloadable Secondary
    // never loses its saved configuration.
    dto.hasSecondary = hasSecondary_;
    if (hasSecondary_)
    {
        const juce::String freshSecondaryState
            = secondaryLiveStateProvider_ ? secondaryLiveStateProvider_() : juce::String();
        if (freshSecondaryState.isNotEmpty())
        {
            secondaryPluginStateBase64_ = freshSecondaryState;
        }
        dto.secondaryDescriptor = secondaryDescriptor_;
        dto.secondaryPluginBundlePath = secondaryPluginBundlePath_;
        dto.secondaryPluginStateBase64 = secondaryPluginStateBase64_;
        dto.secondaryForcedMidiChannel = secondaryForcedMidiChannel_;
    }
    for (const auto& kv : drumLabels_)
    {
        if (kv.second.manual.isNotEmpty())
        {
            dto.drumNoteNameOverrides.push_back({ kv.first, kv.second.manual });
        }
        if (kv.second.autoPlugin.isNotEmpty())
        {
            dto.drumNoteNameAutoPlugin.push_back({ kv.first, kv.second.autoPlugin });
        }
    }
    for (const auto& cptr : clips_)
    {
        if (cptr == nullptr)
        {
            continue;
        }
        ProjectFileExperimentalInstrumentClipV1 c;
        c.id = cptr->id;
        c.name = cptr->name;
        c.bpm = cptr->pattern.bpm;
        c.startSamples = cptr->startSamples;
        c.lengthSamples = cptr->lengthSamples;
        c.timelineAnchorSamples.emplace(cptr->timelineAnchorSamples);
        c.laneStartFractionPermille = cptr->laneStartFractionPermille;
        c.laneEndFractionPermille = cptr->laneEndFractionPermille;
        c.midiRollVisibleStartSamples = cptr->midiRollVisibleStartSamples;
        c.midiRollSamplesPerPixel = cptr->midiRollSamplesPerPixel;
        c.midiRollFollowEnabled = cptr->midiRollFollowEnabled;
        c.ticksPerQuarter = juce::jmax(1, cptr->pattern.ticksPerQuarter);
        for (const auto& nn : cptr->pattern.timelineNotes)
        {
            ProjectFileExperimentalTimelineNoteV12 t;
            t.midiNote = nn.midiNote;
            t.velocity = nn.velocity;
            t.offVelocity = sanitizeMidiNoteOffVelocity(nn.offVelocity);
            t.channel = (int)juce::jlimit(1, 16, (int)nn.channel);
            t.startTick = nn.startTick;
            t.durationTicks = nn.durationTicks;
            t.uid = nn.uid;
            t.editorSelected = nn.editorSelected;
            c.timelineNotes.push_back(std::move(t));
        }
        for (const auto& cp : cptr->pattern.ccPoints)
        {
            ProjectFileExperimentalMidiCcPointV19 p;
            p.startTick = cp.startTick;
            p.controller = (int)cp.controller;
            p.value = (int)cp.value;
            p.channel = (int)cp.channel;
            p.interpolationToNext = cp.interpolationToNext == MidiCcInterpolation::linear ? 1 : 0;
            c.ccPoints.push_back(p);
        }
        for (const auto& pp : cptr->pattern.pitchBendPoints)
        {
            ProjectFileExperimentalMidiPitchBendPointV24 p;
            p.startTick = pp.startTick;
            p.value = pp.value;
            p.channel = (int)pp.channel;
            c.pitchBendPoints.push_back(p);
        }
        dto.clips.push_back(std::move(c));
    }
    return dto;
}

bool InstrumentTrackController::getProxyMetadataForCheckpoint(
    ProjectFileProxyMetadataV20& out, bool& outSavedStatePairingProven) const
{
    outSavedStatePairingProven = false;
    if (!hasProxyMetadata_)
    {
        return false;
    }
    out = proxyMetadata_;
    // NO live-revision stamping here (deliberate asymmetry with the save DTO builder above):
    // the metadata-only checkpoint saves no plugin-state blob, and the live semantic revision
    // may have moved since the last Save without any user edit (notification-volatile
    // Primaries). Stamping it would forge or destroy §12.3 pairing evidence.
    //
    // First-generation proof instead: `savedPrimaryBlob_` is the revision that provably
    // belongs to the blob inside the last successfully saved/loaded main project file
    // (promoted only on confirmed full Save / load restore). When the publication rendered
    // at EXACTLY that revision, the on-disk blob is by construction the state the generation
    // rendered — stamp save-pairing without requiring a prior proxy block. Monotonic
    // revisions make the equality itself the proof: any plugin replacement, preset restore
    // or later edit bumps past the record and the equality can never reoccur. When not
    // proven, the checkpoint transaction preserves the stamp already recorded in the saved
    // file, or refuses (metadata stays pending for the next Save).
    if (savedPrimaryBlob_.provesPublication(out.primaryStateRevisionAtPublish))
    {
        out.primaryStateRevisionAtSave = out.primaryStateRevisionAtPublish;
        outSavedStatePairingProven = true;
    }
    return true;
}

std::vector<ProjectFileExperimentalInstrumentTrackV1> InstrumentTrackController::buildExperimentalInstrumentMusicalUndoBlock() const
{
    if (!trackActive_)
    {
        return {};
    }
    ProjectFileExperimentalInstrumentTrackV1 dto = buildExperimentalInstrumentProjectBlock();
    stripExperimentalInstrumentTrackPluginFieldsForUndo(dto);
    return { std::move(dto) };
}

void InstrumentTrackController::applyExperimentalInstrumentMusicalUndoBlock(
    const std::vector<ProjectFileExperimentalInstrumentTrackV1>& tracks)
{
    if (!trackActive_)
    {
        return;
    }
    const ProjectFileExperimentalInstrumentTrackV1* chosen = nullptr;
    for (const auto& t : tracks)
    {
        if (!t.enabled || t.instrumentKind != experimentalInstrumentKind_)
        {
            continue;
        }
        const bool unspecifiedTrackBinding = (t.trackId == static_cast<TrackId>(0));
        if (!unspecifiedTrackBinding && t.trackId != experimentalDomainTrackId_)
        {
            continue;
        }
        chosen = &t;
        break;
    }
    if (chosen == nullptr)
    {
        return;
    }

    // `drumLabels_` (manual + auto layers) is not loaded from `chosen`: musical undo DTOs strip overrides and
    // equality ignores them, so row renames survive note undo/redo.

    powerOn_ = chosen->powerOn;
    muted_ = chosen->muted;
    if (chosen->requiredKitName.isNotEmpty())
    {
        requiredKitName_ = chosen->requiredKitName;
    }
    struct LiveMidiRollViewport
    {
        std::int64_t visibleStartSamples = 0;
        double samplesPerPixel = 0.0;
        bool followEnabled = false;
    };
    std::unordered_map<InstrumentMidiClipId, LiveMidiRollViewport> liveMidiRollByClipId;
    liveMidiRollByClipId.reserve(clips_.size());
    for (const auto& cp : clips_)
    {
        if (cp == nullptr || cp->id == InstrumentMidiClipId{ 0 })
        {
            continue;
        }
        liveMidiRollByClipId.emplace(cp->id,
                                     LiveMidiRollViewport{ cp->midiRollVisibleStartSamples,
                                                           cp->midiRollSamplesPerPixel,
                                                           cp->midiRollFollowEnabled });
    }

    clips_.clear();
    InstrumentMidiClipId maxId = 0;
    for (const auto& cdto : chosen->clips)
    {
        auto clip = std::make_unique<InstrumentMidiClip>();
        clip->id = static_cast<InstrumentMidiClipId>(cdto.id);
        maxId = juce::jmax(maxId, clip->id);
        clip->name = cdto.name;
        clip->pattern.bpm = cdto.bpm;
        clip->laneStartFractionPermille = cdto.laneStartFractionPermille;
        clip->laneEndFractionPermille = cdto.laneEndFractionPermille;
        if (const auto it = liveMidiRollByClipId.find(clip->id); it != liveMidiRollByClipId.end())
        {
            clip->midiRollVisibleStartSamples
                = juce::jmax(std::int64_t{ 0 }, it->second.visibleStartSamples);
            clip->midiRollSamplesPerPixel = it->second.samplesPerPixel;
            if (!std::isfinite(clip->midiRollSamplesPerPixel) || clip->midiRollSamplesPerPixel < 0.0)
            {
                clip->midiRollSamplesPerPixel = 0.0;
            }
            clip->midiRollFollowEnabled = it->second.followEnabled;
        }
        else
        {
            clip->midiRollVisibleStartSamples = juce::jmax(std::int64_t{ 0 }, cdto.midiRollVisibleStartSamples);
            clip->midiRollSamplesPerPixel = cdto.midiRollSamplesPerPixel;
            if (!std::isfinite(clip->midiRollSamplesPerPixel) || clip->midiRollSamplesPerPixel < 0.0)
            {
                clip->midiRollSamplesPerPixel = 0.0;
            }
            clip->midiRollFollowEnabled = cdto.midiRollFollowEnabled;
        }
        clip->startSamples = juce::jmax(std::int64_t{0}, cdto.startSamples);
        clip->lengthSamples = cdto.lengthSamples;
        clip->timelineAnchorSamples = cdto.timelineAnchorSamples.value_or(cdto.startSamples);
        clip->pattern.ticksPerQuarter = juce::jmax(1, cdto.ticksPerQuarter);
        for (const auto& tn : cdto.timelineNotes)
        {
            TimelineMidiNote n;
            n.midiNote = tn.midiNote;
            n.velocity = tn.velocity;
            n.offVelocity = sanitizeMidiNoteOffVelocity(tn.offVelocity);
            n.channel = (std::uint8_t)juce::jlimit(1, 16, tn.channel);
            n.startTick = tn.startTick;
            n.durationTicks = juce::jmax<std::int64_t>(1, tn.durationTicks);
            n.uid = tn.uid;
            n.editorSelected = tn.editorSelected;
            clip->pattern.timelineNotes.push_back(n);
        }
        copyAndNormalizeCcPointsFromDto(cdto, *clip);
        clips_.push_back(std::move(clip));
    }
    for (auto& cp : clips_)
    {
        if (cp == nullptr)
        {
            continue;
        }
        double sr = timelineSampleRate_;
        if (sr <= 0.0 || !std::isfinite(sr))
        {
            sr = 48000.0;
        }
        const std::int64_t tlen = timelinePatternLengthSamples(cp->pattern, sr);
        if (tlen > 0 && cp->lengthSamples <= 0)
        {
            cp->lengthSamples = tlen;
        }
    }
    nextClipId_ = maxId + 1;
    pruneInstrumentMidiClipSelectionToExistingClips();
    instrumentLoaded_ = computeInstrumentLoadedFromHost();
    publishRenderSnapshot();
    sendChangeMessage();
}

void InstrumentTrackController::restoreExperimentalInstrumentFromProject(
    const std::vector<ProjectFileExperimentalInstrumentTrackV1>& tracks,
    const std::vector<ProjectFileTrackV1>* persistedSerializedTrackRows)
{
    const ProjectFileExperimentalInstrumentTrackV1* chosen = selectedFirstEnabledSupportedExperimentalInstrumentPayload(tracks);
    if (chosen == nullptr)
    {
        clearExperimentalInstrumentStateForProjectLoad();
        sendChangeMessage();
        return;
    }
    restoreExperimentalInstrumentSingleProjectRow(*chosen, persistedSerializedTrackRows);
}

void InstrumentTrackController::restoreExperimentalInstrumentSingleProjectRow(
    const ProjectFileExperimentalInstrumentTrackV1& chosen,
    const std::vector<ProjectFileTrackV1>* persistedSerializedTrackRows)
{
    clearExperimentalInstrumentStateForProjectLoad();

    if (chosen.instrumentKind == "MidiContent")
    {
        // Phase B: MidiContent rows bind strictly by id to a TrackKind::Midi session row — the
        // instrument resolver below would otherwise fall back to the first Instrument lane and
        // misdeliver these clips.
        experimentalDomainTrackId_ = kInvalidTrackId;
        if (session_ != nullptr && chosen.trackId != kInvalidTrackId
            && chosen.trackId != static_cast<TrackId>(0))
        {
            if (const auto snapMidi = session_->loadSessionSnapshotForAudioThread())
            {
                const int ix = snapMidi->findTrackIndexById(chosen.trackId);
                if (ix >= 0 && snapMidi->getTrack(ix).getKind() == TrackKind::Midi)
                {
                    experimentalDomainTrackId_ = chosen.trackId;
                }
            }
        }
    }
    else
    {
        experimentalDomainTrackId_
            = resolveExperimentalInstrumentBindLaneId(session_, chosen.trackId, persistedSerializedTrackRows);
    }

    std::shared_ptr<const SessionSnapshot> snap;
    if (session_ != nullptr)
    {
        snap = session_->loadSessionSnapshotForAudioThread();
    }

    trackActive_ = true;
    bool power = chosen.powerOn;
    bool mute = chosen.muted;
    if (snap != nullptr && experimentalDomainTrackId_ != kInvalidTrackId)
    {
        const int ix = snap->findTrackIndexById(experimentalDomainTrackId_);
        if (ix >= 0)
        {
            const Track& tr = snap->getTrack(ix);
            power = !tr.isTrackOff();
            mute = tr.isMuted();
        }
    }
    powerOn_ = power;
    muted_ = mute;
    isActive_ = false;
    requiredKitName_ = chosen.requiredKitName;
    if (chosen.instrumentKind == "GrooveAgentSE" && requiredKitName_.isEmpty())
    {
        requiredKitName_ = "FiftySixDegreesModified";
    }
    pendingProjectGrooveAutoload_ = chosen.pluginWasLoadedOnSave && chosen.instrumentKind == "GrooveAgentSE";
    pendingProjectHalionSonicAutoload_ = chosen.pluginWasLoadedOnSave && chosen.instrumentKind == "HALionSonic";
    pendingAdvisoryPluginBundlePath_ = chosen.pluginBundlePath;
    pendingInstrumentKind_ = chosen.instrumentKind;
    experimentalInstrumentKind_ = chosen.instrumentKind;
    pendingPluginStateBase64_ = chosen.pluginStateBase64;
    pendingPluginWasLoadedOnSave_ = chosen.pluginWasLoadedOnSave;
    // v20 proxy/identity round-trip (P1B): reader-validated values; malformed proxy metadata
    // already degraded to "no proxy" in ProjectFile (never a load failure, PI-025).
    persistedPluginVersion_ = chosen.pluginVersion;
    hasProxyMetadata_ = chosen.hasProxy;
    proxyMetadata_ = chosen.hasProxy ? chosen.proxy : ProjectFileProxyMetadataV20{};
    proxyUpdateMode_ = chosen.proxyUpdateMode.isNotEmpty() ? chosen.proxyUpdateMode : juce::String("manual");
    // v21 Secondary restore (P2): reader-validated values; absent ⇒ unassigned. Restoring these
    // fields never touches the Primary restore state above.
    hasSecondary_ = chosen.hasSecondary;
    secondaryDescriptor_ = chosen.hasSecondary ? chosen.secondaryDescriptor
                                               : ProjectFileGenericVst3DescriptorV1{};
    secondaryPluginBundlePath_ = chosen.hasSecondary ? chosen.secondaryPluginBundlePath
                                                     : juce::String();
    secondaryPluginStateBase64_ = chosen.hasSecondary ? chosen.secondaryPluginStateBase64
                                                      : juce::String();
    secondaryForcedMidiChannel_ = chosen.hasSecondary ? chosen.secondaryForcedMidiChannel : 0;
    if (chosen.instrumentKind == "GenericVst3")
    {
        pendingProjectGrooveAutoload_ = false;
        pendingProjectHalionSonicAutoload_ = false;
        pendingAdvisoryPluginBundlePath_ = chosen.pluginBundlePath;
        pendingGenericVst3Descriptor_ = chosen.genericVst3Descriptor;
        pendingGenericVst3DescriptorValid_ = chosen.hasGenericVst3Descriptor;
        pendingProjectGenericVst3Autoload_
            = chosen.hasGenericVst3Descriptor || chosen.pluginWasLoadedOnSave || chosen.pluginBundlePath.isNotEmpty();
        // Retain the saved Primary identity/state beyond the one-shot autoload attempt: the
        // pending fields above are consumed (cleared) by `runPendingGenericVst3ProjectAutoload`
        // even when instantiation fails, and the save DTO builder otherwise reads only the live
        // host — which is empty exactly when the plugin is unavailable. Without these copies a
        // Save on a machine lacking the plugin silently strips the descriptor, bundle path and
        // state blob from the project file (the A→B→A collaboration round-trip fault).
        persistedGenericVst3DescriptorValid_ = chosen.hasGenericVst3Descriptor;
        persistedGenericVst3Descriptor_ = chosen.genericVst3Descriptor;
        persistedPrimaryBundlePath_ = chosen.pluginBundlePath;
        persistedPrimaryStateBase64_ = chosen.pluginStateBase64;
    }

    drumLabels_.clear();
    for (const auto& kv : chosen.drumNoteNameOverrides)
    {
        if (kv.first >= 0 && kv.first <= 127 && kv.second.isNotEmpty())
        {
            drumLabels_[kv.first].manual = kv.second;
        }
    }
    for (const auto& kv : chosen.drumNoteNameAutoPlugin)
    {
        if (kv.first >= 0 && kv.first <= 127 && kv.second.isNotEmpty())
        {
            drumLabels_[kv.first].autoPlugin = kv.second;
        }
    }

    InstrumentMidiClipId maxId = 0;
    for (const auto& cdto : chosen.clips)
    {
        auto clip = std::make_unique<InstrumentMidiClip>();
        clip->id = static_cast<InstrumentMidiClipId>(cdto.id);
        maxId = juce::jmax(maxId, clip->id);
        clip->name = cdto.name;
        clip->pattern.bpm = cdto.bpm;
        clip->laneStartFractionPermille = cdto.laneStartFractionPermille;
        clip->laneEndFractionPermille = cdto.laneEndFractionPermille;
        clip->midiRollVisibleStartSamples = juce::jmax(std::int64_t{0}, cdto.midiRollVisibleStartSamples);
        clip->midiRollSamplesPerPixel = cdto.midiRollSamplesPerPixel;
        if (!std::isfinite(clip->midiRollSamplesPerPixel) || clip->midiRollSamplesPerPixel < 0.0)
        {
            clip->midiRollSamplesPerPixel = 0.0;
        }
        clip->midiRollFollowEnabled = cdto.midiRollFollowEnabled;
        clip->startSamples = juce::jmax(std::int64_t{0}, cdto.startSamples);
        clip->lengthSamples = cdto.lengthSamples;
        clip->timelineAnchorSamples = cdto.timelineAnchorSamples.value_or(cdto.startSamples);
        clip->pattern.ticksPerQuarter = juce::jmax(1, cdto.ticksPerQuarter);
        for (const auto& tn : cdto.timelineNotes)
        {
            TimelineMidiNote n;
            n.midiNote = tn.midiNote;
            n.velocity = tn.velocity;
            n.offVelocity = sanitizeMidiNoteOffVelocity(tn.offVelocity);
            n.channel = (std::uint8_t)juce::jlimit(1, 16, tn.channel);
            n.startTick = tn.startTick;
            n.durationTicks = juce::jmax<std::int64_t>(1, tn.durationTicks);
            n.uid = tn.uid;
            n.editorSelected = tn.editorSelected;
            clip->pattern.timelineNotes.push_back(n);
        }
        copyAndNormalizeCcPointsFromDto(cdto, *clip);
        clips_.push_back(std::move(clip));
    }
    // Clips always play at the project tempo: per-clip bpm stored by older project files is overridden
    // here, before any length derivation below (project musical time is applied before instrument restore).
    if (session_ != nullptr)
    {
        const ProjectMusicalTime musicalTime = sanitizeProjectMusicalTime(session_->getProjectMusicalTime());
        for (auto& cp : clips_)
        {
            if (cp != nullptr)
            {
                cp->pattern.bpm = musicalTime.bpm;
            }
        }
    }
    for (auto& cp : clips_)
    {
        if (cp == nullptr)
        {
            continue;
        }
        double sr = timelineSampleRate_;
        if (sr <= 0.0 || !std::isfinite(sr))
        {
            sr = 48000.0;
        }
        const std::int64_t tlen = timelinePatternLengthSamples(cp->pattern, sr);
        if (tlen > 0 && cp->lengthSamples <= 0)
        {
            cp->lengthSamples = tlen;
        }
    }
    nextClipId_ = maxId + 1;
    selectedClipIds_.clear();
    instrumentLoaded_ = computeInstrumentLoadedFromHost();
    publishRenderSnapshot();
    sendChangeMessage();
}

void InstrumentTrackController::runPendingGrooveAgentProjectAutoload(ExperimentalInstrumentHost& host,
                                                                    juce::String& outWarning)
{
    outWarning.clear();
    if (deferPendingAutoloadWhileOff())
    {
        return; // track Off: keep the saved plug-in as data, load nothing
    }
    if (!trackActive_ || !pendingProjectGrooveAutoload_ || pendingInstrumentKind_ != "GrooveAgentSE")
    {
        pendingProjectGrooveAutoload_ = false;
        pendingPluginStateBase64_.clear();
        syncShellWithHostState();
        return;
    }

    pendingProjectGrooveAutoload_ = false;
    const juce::String pendingB64 = pendingPluginStateBase64_;
    pendingPluginStateBase64_.clear();

    mini_daw::Vst3GrooveCacheLoadCandidate v2Cand;
    mini_daw::Vst3GrooveCacheLoadCandidate v1Cand;
    juce::String info;
    const juce::File advisory(pendingAdvisoryPluginBundlePath_);

    if (!mini_daw::tryLoadGrooveAgentCacheCandidates(advisory, v2Cand, v1Cand, info))
    {
        if (info.isNotEmpty())
        {
            outWarning = info;
        }
        mini_daw::writeVst3OopScanDiagnosticLogLine("project-autoload: failed, project remains editable");
        juce::Logger::writeToLog("[project-autoload] Groove Agent SE autoload skipped: " + info);
        syncShellWithHostState();
        return;
    }

    juce::MemoryBlock decodedState;
    const juce::MemoryBlock* statePtr = nullptr;
    juce::String stateRestoreHostWarning;

    if (pendingB64.isNotEmpty())
    {
        juce::MemoryOutputStream mos;
        if (!juce::Base64::convertFromBase64(mos, pendingB64))
        {
            ExperimentalInstrumentHost::appendInstrumentHostLogLine(
                "plugin-state: restore failed message=\"invalid base64 in project file\"");
            outWarning = "Groove Agent plug-in state in this project could not be decoded. "
                         "Open the instrument editor and load the kit manually if audio is silent.";
            if (requiredKitName_.isNotEmpty())
            {
                outWarning << " Kit hint: " << requiredKitName_ << ".";
            }
        }
        else
        {
            decodedState.replaceAll(mos.getData(), mos.getDataSize());
            if (decodedState.getSize() > 0)
            {
                statePtr = &decodedState;
            }
        }
    }
    else
    {
        ExperimentalInstrumentHost::appendInstrumentHostLogLine("plugin-state: restore skipped reason=no-state");
    }

    const auto buildTag = [](const mini_daw::Vst3GrooveCacheLoadCandidate& c) -> const char* {
        if (c.tier == mini_daw::Vst3ExperimentalCacheTier::V2)
        {
            return c.pathRepairUsed ? "project-autoload-repaired-cache-v2" : "project-autoload-cached-v2";
        }
        return c.pathRepairUsed ? "project-autoload-repaired-cache-v1" : "project-autoload-cached-v1";
    };

    const auto tryLoadFromCandidate = [&](const mini_daw::Vst3GrooveCacheLoadCandidate& cand) -> juce::Result {
        if (!cand.valid || cand.descriptions.empty())
        {
            return juce::Result::fail("no candidate");
        }
        return host.loadInstrumentFromDescription(
            cand.descriptions.front(),
            cand.resolvedBundle,
            buildTag(cand),
            statePtr,
            (statePtr != nullptr) ? &stateRestoreHostWarning : nullptr);
    };

    juce::Result loadResult = juce::Result::fail("");

    if (v2Cand.valid)
    {
        loadResult = tryLoadFromCandidate(v2Cand);
        if (loadResult.wasOk())
        {
            mini_daw::writeVst3OopScanDiagnosticLogLine("project-autoload: cache source=v2 load=ok");
        }
        else
        {
            mini_daw::writeVst3OopScanDiagnosticLogLine(
                "project-autoload: cache source=v2 load=failed falling_back=v1 message=\""
                + loadResult.getErrorMessage() + "\"");
        }
    }

    if (!loadResult.wasOk() && !v2Cand.valid)
    {
        const juce::File scanTarget = [&]() -> juce::File {
            if (advisory.exists())
            {
                return advisory;
            }
            if (v1Cand.valid && v1Cand.resolvedBundle.exists())
            {
                return v1Cand.resolvedBundle;
            }
            return mini_daw::getGrooveAgentSeVst3BundlePathForOopScanFallback();
        }();

        if (scanTarget.exists())
        {
            mini_daw::writeVst3OopScanDiagnosticLogLine(
                "project-autoload: v2 cache miss, OOP scan start target=\"" + scanTarget.getFullPathName() + "\"");
            const mini_daw::Vst3OopScanResult scanOut = mini_daw::runVst3OopScanBlocking(scanTarget);
            const bool scanOk = (scanOut.outcome == mini_daw::Vst3OopScanOutcome::Success)
                                 && !scanOut.descriptions.empty();
            if (scanOk)
            {
                loadResult = host.loadInstrumentFromDescription(
                    scanOut.descriptions.front(),
                    scanTarget,
                    "project-autoload-oop-fresh-v2",
                    statePtr,
                    (statePtr != nullptr) ? &stateRestoreHostWarning : nullptr);
                if (loadResult.wasOk())
                {
                    mini_daw::writeVst3OopScanDiagnosticLogLine(
                        "project-autoload: cache source=v2-fresh-scan load=ok");
                }
                else
                {
                    mini_daw::writeVst3OopScanDiagnosticLogLine(
                        "project-autoload: v2 fresh scan load=failed message=\"" + loadResult.getErrorMessage()
                        + "\" falling_back=v1");
                }
            }
            else
            {
                mini_daw::writeVst3OopScanDiagnosticLogLine(
                    "project-autoload: OOP scan did not yield usable descriptions; falling_back=v1");
            }
        }
        else
        {
            mini_daw::writeVst3OopScanDiagnosticLogLine(
                "project-autoload: v2 cache miss, no OOP scan target on disk; falling_back=v1");
        }
    }

    if (!loadResult.wasOk() && v1Cand.valid)
    {
        loadResult = tryLoadFromCandidate(v1Cand);
        if (loadResult.wasOk())
        {
            mini_daw::writeVst3OopScanDiagnosticLogLine("project-autoload: cache source=v1 load=ok");
        }
        else
        {
            mini_daw::writeVst3OopScanDiagnosticLogLine(
                "project-autoload: cache source=v1 load=failed message=\"" + loadResult.getErrorMessage() + "\"");
        }
    }

    if (!loadResult.wasOk())
    {
        if (outWarning.isNotEmpty())
        {
            outWarning << "\n\n";
        }
        outWarning << loadResult.getErrorMessage();
        mini_daw::writeVst3OopScanDiagnosticLogLine("project-autoload: failed, project remains editable");
        juce::Logger::writeToLog("[project-autoload] Groove Agent load failed: " + loadResult.getErrorMessage());
    }
    else if (statePtr != nullptr && stateRestoreHostWarning.isEmpty())
    {
        adoptSavedStatePairingAfterLoadRestore(host); // the saved blob is the live state now
    }

    if (stateRestoreHostWarning.isNotEmpty())
    {
        if (outWarning.isNotEmpty())
        {
            outWarning << "\n\n";
        }
        outWarning << stateRestoreHostWarning;
        if (requiredKitName_.isNotEmpty())
        {
            outWarning << " Kit hint: " << requiredKitName_ << ".";
        }
    }

    syncShellWithHostState();
}

void InstrumentTrackController::runPendingHalionSonicProjectAutoload(ExperimentalInstrumentHost& host,
                                                                     juce::String& outWarning)
{
    outWarning.clear();
    if (deferPendingAutoloadWhileOff())
    {
        return; // track Off: keep the saved plug-in as data, load nothing
    }
    if (!trackActive_ || !pendingProjectHalionSonicAutoload_ || pendingInstrumentKind_ != "HALionSonic")
    {
        pendingProjectHalionSonicAutoload_ = false;
        pendingPluginStateBase64_.clear();
        syncShellWithHostState();
        return;
    }

    pendingProjectHalionSonicAutoload_ = false;
    const juce::String pendingB64 = pendingPluginStateBase64_;
    pendingPluginStateBase64_.clear();

    mini_daw::Vst3GrooveCacheLoadCandidate v2Cand;
    mini_daw::Vst3GrooveCacheLoadCandidate v1Cand;
    juce::String info;
    const juce::File advisory(pendingAdvisoryPluginBundlePath_);

    if (!mini_daw::tryLoadHalionSonicCacheCandidates(advisory, v2Cand, v1Cand, info))
    {
        if (info.isNotEmpty())
        {
            outWarning = info;
        }
        mini_daw::writeVst3OopScanDiagnosticLogLine("project-autoload-halion: failed, project remains editable");
        juce::Logger::writeToLog("[project-autoload-halion] HALion Sonic autoload skipped: " + info);
        syncShellWithHostState();
        return;
    }

    juce::MemoryBlock decodedState;
    const juce::MemoryBlock* statePtr = nullptr;
    juce::String stateRestoreHostWarning;

    if (pendingB64.isNotEmpty())
    {
        juce::MemoryOutputStream mos;
        if (!juce::Base64::convertFromBase64(mos, pendingB64))
        {
            ExperimentalInstrumentHost::appendInstrumentHostLogLine(
                "plugin-state: restore failed message=\"invalid base64 in project file\"");
            outWarning = "HALion Sonic plug-in state in this project could not be decoded. "
                         "Open the instrument editor and load a patch manually if audio is silent.";
        }
        else
        {
            decodedState.replaceAll(mos.getData(), mos.getDataSize());
            if (decodedState.getSize() > 0)
            {
                statePtr = &decodedState;
            }
        }
    }
    else
    {
        ExperimentalInstrumentHost::appendInstrumentHostLogLine("plugin-state: restore skipped reason=no-state");
    }

    const auto buildTag = [](const mini_daw::Vst3GrooveCacheLoadCandidate& c) -> const char* {
        if (c.tier == mini_daw::Vst3ExperimentalCacheTier::V2)
        {
            return c.pathRepairUsed ? "project-autoload-halion-repaired-cache-v2" : "project-autoload-halion-cached-v2";
        }
        return c.pathRepairUsed ? "project-autoload-halion-repaired-cache-v1" : "project-autoload-halion-cached-v1";
    };

    const auto tryLoadFromCandidate = [&](const mini_daw::Vst3GrooveCacheLoadCandidate& cand) -> juce::Result {
        if (!cand.valid || cand.descriptions.empty())
        {
            return juce::Result::fail("no candidate");
        }
        return host.loadInstrumentFromDescription(
            cand.descriptions.front(),
            cand.resolvedBundle,
            buildTag(cand),
            statePtr,
            (statePtr != nullptr) ? &stateRestoreHostWarning : nullptr);
    };

    juce::Result loadResult = juce::Result::fail("");

    if (v2Cand.valid)
    {
        loadResult = tryLoadFromCandidate(v2Cand);
        if (loadResult.wasOk())
        {
            mini_daw::writeVst3OopScanDiagnosticLogLine("project-autoload-halion: cache source=v2 load=ok");
        }
        else
        {
            mini_daw::writeVst3OopScanDiagnosticLogLine(
                "project-autoload-halion: cache source=v2 load=failed falling_back=v1 message=\""
                + loadResult.getErrorMessage() + "\"");
        }
    }

    if (!loadResult.wasOk() && !v2Cand.valid)
    {
        const juce::File scanTarget = [&]() -> juce::File {
            if (advisory.exists())
            {
                return advisory;
            }
            if (v1Cand.valid && v1Cand.resolvedBundle.exists())
            {
                return v1Cand.resolvedBundle;
            }
            return mini_daw::getHalionSonicVst3BundlePathForOopScanFallback();
        }();

        if (scanTarget.exists())
        {
            mini_daw::writeVst3OopScanDiagnosticLogLine(
                "project-autoload-halion: v2 cache miss, OOP scan start target=\""
                + scanTarget.getFullPathName() + "\"");
            const mini_daw::Vst3OopScanResult scanOut = mini_daw::runVst3OopScanBlocking(scanTarget);
            const bool scanOk = (scanOut.outcome == mini_daw::Vst3OopScanOutcome::Success)
                                 && !scanOut.descriptions.empty();
            if (scanOk)
            {
                loadResult = host.loadInstrumentFromDescription(
                    scanOut.descriptions.front(),
                    scanTarget,
                    "project-autoload-halion-oop-fresh-v2",
                    statePtr,
                    (statePtr != nullptr) ? &stateRestoreHostWarning : nullptr);
                if (loadResult.wasOk())
                {
                    mini_daw::writeVst3OopScanDiagnosticLogLine(
                        "project-autoload-halion: cache source=v2-fresh-scan load=ok");
                }
                else
                {
                    mini_daw::writeVst3OopScanDiagnosticLogLine(
                        "project-autoload-halion: v2 fresh scan load=failed message=\""
                        + loadResult.getErrorMessage() + "\" falling_back=v1");
                }
            }
            else
            {
                mini_daw::writeVst3OopScanDiagnosticLogLine(
                    "project-autoload-halion: OOP scan did not yield usable descriptions; falling_back=v1");
            }
        }
        else
        {
            mini_daw::writeVst3OopScanDiagnosticLogLine(
                "project-autoload-halion: v2 cache miss, no OOP scan target on disk; falling_back=v1");
        }
    }

    if (!loadResult.wasOk() && v1Cand.valid)
    {
        loadResult = tryLoadFromCandidate(v1Cand);
        if (loadResult.wasOk())
        {
            mini_daw::writeVst3OopScanDiagnosticLogLine("project-autoload-halion: cache source=v1 load=ok");
        }
        else
        {
            mini_daw::writeVst3OopScanDiagnosticLogLine(
                "project-autoload-halion: cache source=v1 load=failed message=\"" + loadResult.getErrorMessage()
                + "\"");
        }
    }

    if (!loadResult.wasOk())
    {
        if (outWarning.isNotEmpty())
        {
            outWarning << "\n\n";
        }
        outWarning << loadResult.getErrorMessage();
        mini_daw::writeVst3OopScanDiagnosticLogLine("project-autoload-halion: failed, project remains editable");
        juce::Logger::writeToLog("[project-autoload-halion] HALion Sonic load failed: " + loadResult.getErrorMessage());
    }
    else if (statePtr != nullptr && stateRestoreHostWarning.isEmpty())
    {
        adoptSavedStatePairingAfterLoadRestore(host); // the saved blob is the live state now
    }

    if (stateRestoreHostWarning.isNotEmpty())
    {
        if (outWarning.isNotEmpty())
        {
            outWarning << "\n\n";
        }
        outWarning << stateRestoreHostWarning;
        if (requiredKitName_.isNotEmpty())
        {
            outWarning << " Kit hint: " << requiredKitName_ << ".";
        }
    }

    syncShellWithHostState();
}

void InstrumentTrackController::runPendingGenericVst3ProjectAutoload(ExperimentalInstrumentHost& host,
                                                                     juce::String& outWarning)
{
    outWarning.clear();
    if (deferPendingAutoloadWhileOff())
    {
        return; // track Off: keep the saved plug-in as data, load nothing
    }
    const bool kindIsGeneric = experimentalInstrumentKind_ == "GenericVst3"
                               || pendingInstrumentKind_ == "GenericVst3";
    if (!trackActive_ || !pendingProjectGenericVst3Autoload_ || !kindIsGeneric)
    {
        appendProjectLoadDiagnosticLine(
            "load: GenericVst3 autoload skipped trackActive=" + juce::String(trackActive_ ? "yes" : "no")
            + " pendingAutoload=" + juce::String(pendingProjectGenericVst3Autoload_ ? "yes" : "no")
            + " kindIsGeneric=" + juce::String(kindIsGeneric ? "yes" : "no"));
        pendingProjectGenericVst3Autoload_ = false;
        pendingGenericVst3DescriptorValid_ = false;
        pendingPluginStateBase64_.clear();
        syncShellWithHostState();
        return;
    }

    pendingProjectGenericVst3Autoload_ = false;
    const bool hadDescriptor = pendingGenericVst3DescriptorValid_;
    const ProjectFileGenericVst3DescriptorV1 savedDescriptor = pendingGenericVst3Descriptor_;
    const juce::String savedBundlePath = pendingAdvisoryPluginBundlePath_;
    const juce::String pendingB64 = pendingPluginStateBase64_;
    pendingGenericVst3DescriptorValid_ = false;
    pendingPluginStateBase64_.clear();

    appendProjectLoadDiagnosticLine(
        "load: GenericVst3 autoload begin trackId=" + juce::String((juce::int64)experimentalDomainTrackId_)
        + " hadDescriptor=" + juce::String(hadDescriptor ? "yes" : "no") + " bundlePath=\"" + savedBundlePath
        + "\" statePresent=" + juce::String(pendingB64.isNotEmpty() ? "yes" : "no") + " stateBase64Len="
        + juce::String(pendingB64.length()));

    juce::MemoryBlock decodedState;
    const juce::MemoryBlock* statePtr = nullptr;
    juce::String stateRestoreHostWarning;
    bool stateRestoreFailed = false;
    bool stateRestoreAttempted = false;

    if (pendingB64.isNotEmpty())
    {
        juce::MemoryOutputStream mos;
        if (!juce::Base64::convertFromBase64(mos, pendingB64))
        {
            stateRestoreFailed = true;
            appendProjectLoadDiagnosticLine(
                "load: GenericVst3 state decode failed trackId="
                + juce::String((juce::int64)experimentalDomainTrackId_) + " reason=invalid-base64");
            ExperimentalInstrumentHost::appendInstrumentHostLogLine(
                "plugin-state: restore failed message=\"invalid base64 in project file (GenericVst3)\"");
        }
        else
        {
            decodedState.replaceAll(mos.getData(), mos.getDataSize());
            appendProjectLoadDiagnosticLine(
                "load: GenericVst3 state decoded trackId=" + juce::String((juce::int64)experimentalDomainTrackId_)
                + " stateBytes=" + juce::String((juce::int64)decodedState.getSize()));
            if (decodedState.getSize() > 0)
            {
                statePtr = &decodedState;
                stateRestoreAttempted = true;
            }
            else
            {
                appendProjectLoadDiagnosticLine(
                    "load: GenericVst3 state restore skipped trackId="
                    + juce::String((juce::int64)experimentalDomainTrackId_) + " reason=decoded-zero-bytes");
            }
        }
    }
    else
    {
        appendProjectLoadDiagnosticLine(
            "load: GenericVst3 state restore skipped trackId="
            + juce::String((juce::int64)experimentalDomainTrackId_) + " reason=no-state-in-project");
    }

    juce::String displayName = savedDescriptor.name;
    if (displayName.isEmpty() && session_ != nullptr && experimentalDomainTrackId_ != kInvalidTrackId)
    {
        if (const auto snap = session_->loadSessionSnapshotForAudioThread())
        {
            const int ix = snap->findTrackIndexById(experimentalDomainTrackId_);
            if (ix >= 0)
            {
                displayName = snap->getTrack(ix).getName();
            }
        }
    }

    const mini_daw::GenericVst3ProjectLoadResolution resolved = mini_daw::tryResolveGenericVst3ForProjectLoad(
        hadDescriptor,
        savedDescriptor,
        savedBundlePath,
        displayName);

    if (!resolved.resolved)
    {
        const juce::String label = displayName.isNotEmpty() ? displayName : juce::String("Generic instrument");
        outWarning = label
                     + " could not be loaded (plugin path/descriptor could not be resolved). MIDI clips were "
                       "preserved on a placeholder track.";
        appendProjectLoadDiagnosticLine("load: GenericVst3 autoload resolve failed label=\"" + label + "\"");
        syncShellWithHostState();
        return;
    }

    appendProjectLoadDiagnosticLine("load: GenericVst3 autoload resolved bundle=\"" + resolved.bundle.getFullPathName()
                                    + "\" name=\"" + resolved.description.name + "\"");

    const juce::Result loadResult = host.loadInstrumentFromDescription(
        resolved.description,
        resolved.bundle,
        "project-generic-vst3",
        statePtr,
        (statePtr != nullptr) ? &stateRestoreHostWarning : nullptr);

    if (!loadResult.wasOk())
    {
        const juce::String label = displayName.isNotEmpty() ? displayName : resolved.description.name;
        outWarning = label + " could not be loaded (" + loadResult.getErrorMessage()
                     + "). MIDI clips were preserved on a placeholder track.";
        appendProjectLoadDiagnosticLine(
            "load: GenericVst3 autoload loadInstrumentFromDescription failed trackId="
            + juce::String((juce::int64)experimentalDomainTrackId_) + " message=\""
            + loadResult.getErrorMessage() + "\" stateRestoreAttempted="
            + juce::String(stateRestoreAttempted ? "yes" : "no"));
        juce::Logger::writeToLog("[project-autoload-generic] load failed: " + loadResult.getErrorMessage());
        syncShellWithHostState();
        return;
    }

    if (stateRestoreHostWarning.isNotEmpty())
    {
        stateRestoreFailed = true;
        appendProjectLoadDiagnosticLine(
            "load: GenericVst3 state restore failed trackId="
            + juce::String((juce::int64)experimentalDomainTrackId_) + " reason=\""
            + stateRestoreHostWarning + "\"");
    }
    else if (stateRestoreAttempted)
    {
        appendProjectLoadDiagnosticLine(
            "load: GenericVst3 state restore ok trackId="
            + juce::String((juce::int64)experimentalDomainTrackId_));
        adoptSavedStatePairingAfterLoadRestore(host);
    }

    appendProjectLoadDiagnosticLine(
        "load: GenericVst3 autoload loadInstrumentFromDescription ok trackId="
        + juce::String((juce::int64)experimentalDomainTrackId_) + " stateRestoreAttempted="
        + juce::String(stateRestoreAttempted ? "yes" : "no") + " stateRestoreFailed="
        + juce::String(stateRestoreFailed ? "yes" : "no"));

    if (stateRestoreFailed)
    {
        const juce::String label = displayName.isNotEmpty() ? displayName : resolved.description.name;
        outWarning = label + " loaded, but its saved plugin state could not be restored.";
    }

    syncShellWithHostState();
}

void InstrumentTrackController::adoptSavedStatePairingAfterLoadRestore(ExperimentalInstrumentHost& host) noexcept
{
    // The blob just restored IS the blob in the loaded main project file. Its revision in the
    // session that saved it is `primaryStateRevisionAtSave` (stamped by that Save from the live
    // counter it read together with the blob). The counter of this freshly created host
    // restarted at 0 and sits at 1 after assignment + restore, so without this step the live
    // fingerprint carries revision 1 while a generation published at (say) revision 3 — and
    // saved with the matching stamp 3 — can never match again: a proxy that was Current when
    // saved reopened as Stale although nothing changed. Raising the counter to the stamp makes
    // the live identity read as the saved state's identity; every later bump stays above it.
    // A Save made AFTER a sound edit stamps the higher revision, so a generation rendered before
    // that edit still (correctly) reads Stale. No stamp (0) ⇒ no assumption, old behaviour.
    const std::uint64_t before = host.getPrimarySemanticRevision();
    const std::int64_t stamp = hasProxyMetadata_ ? proxyMetadata_.primaryStateRevisionAtSave : 0;
    std::uint64_t after = before;
    if (stamp > 0)
    {
        after = host.raisePrimarySemanticRevisionToAtLeast((std::uint64_t)stamp);
    }
    appendProjectLoadDiagnosticLine(
        "load: saved-state pairing adopted trackId=" + juce::String((juce::int64)experimentalDomainTrackId_)
        + " revisionAfterRestore=" + juce::String((juce::int64)before) + " stampAtSave=" + juce::String((juce::int64)stamp)
        + " stampAtPublish="
        + juce::String((juce::int64)(hasProxyMetadata_ ? proxyMetadata_.primaryStateRevisionAtPublish : 0))
        + " liveRevision=" + juce::String((juce::int64)after));
    // P1 first-generation pairing (§12.3/§18.4): the post-restore (now seeded) revision is the
    // loaded blob's in-session association. A concurrent notification bump after this read only
    // makes the record stale (a later equality proof fails safely); it can never forge pairing.
    savedPrimaryBlob_.revision = after;
    savedPrimaryBlob_.known = true;
    savedPrimaryBlob_.candidateValid = false;
}

void InstrumentTrackController::setTimelineSampleRate(const double sampleRate) noexcept
{
    // TLD-1 (steering §10.1): the session's persisted timeline reference rate is authoritative for
    // interpreting timeline content (tick→sample baking, clip anchors/windows, derived lengths).
    // Every historical caller passes the current *device* rate; that now only serves as the
    // fallback while the session has no reference yet (fresh session before first load/save).
    // Consequence: an audio-device-rate change no longer reinterprets the stored timeline — the
    // bake stays in the reference domain. The audio callback still consumes baked positions as
    // engine samples 1:1 (the documented, enumerated engine-boundary conversion assigned to a
    // later slice before P1J cross-rate acceptance).
    double effective = sampleRate;
    if (session_ != nullptr)
    {
        effective = session_->timelineSampleRateOr(sampleRate);
    }
    if (effective <= 0.0 || !std::isfinite(effective))
    {
        return;
    }
    if (timelineSampleRate_ == effective)
    {
        return;
    }
    timelineSampleRate_ = effective;
    publishRenderSnapshot();
}

void InstrumentTrackController::notifyClipPatternMutated(const InstrumentMidiClipId clipId) noexcept
{
    juce::ignoreUnused(clipId);
    publishRenderSnapshot();
    sendChangeMessage();
}

void InstrumentTrackController::alignClipTemposToProjectTempo() noexcept
{
    if (session_ == nullptr)
    {
        return;
    }
    const ProjectMusicalTime musicalTime = sanitizeProjectMusicalTime(session_->getProjectMusicalTime());
    bool changed = false;
    for (auto& cp : clips_)
    {
        if (cp != nullptr && cp->pattern.bpm != musicalTime.bpm)
        {
            cp->pattern.bpm = musicalTime.bpm;
            changed = true;
        }
    }
    if (changed)
    {
        notifyClipExperimentalMusicalTimingChanged();
    }
}

void InstrumentTrackController::notifyClipExperimentalMusicalTimingChanged() noexcept
{
    double sr = timelineSampleRate_;
    if (sr <= 0.0 || !std::isfinite(sr))
    {
        sr = 48000.0;
    }
    for (auto& cp : clips_)
    {
        if (cp == nullptr)
        {
            continue;
        }
        cp->startSamples = juce::jmax(std::int64_t{ 0 }, cp->startSamples);

        const std::int64_t tlen = timelinePatternLengthSamples(cp->pattern, sr);
        if (tlen <= 0)
        {
            continue;
        }
        const std::int64_t naturalEndEx = cp->timelineAnchorSamples + tlen;
        const std::int64_t maxLen = naturalEndEx - cp->startSamples;
        if (maxLen < 1)
        {
            // Visible start has moved past the pattern end; pull it back without moving `timelineAnchorSamples`.
            cp->startSamples = juce::jmax(std::int64_t{ 0 }, naturalEndEx - 1);
        }
        cp->lengthSamples = juce::jmax(std::int64_t{ 1 }, cp->lengthSamples);
    }
    publishRenderSnapshot();
    sendChangeMessage();
}

InstrumentMidiClipId InstrumentTrackController::appendImportedTimelineMidiClipAtSamples(
    std::vector<TimelineMidiNote> timelineNotes,
    const std::int64_t startSamples,
    juce::String suggestedName)
{
    if (!trackActive_)
    {
        return 0;
    }

    auto clip = std::make_unique<InstrumentMidiClip>();
    clip->id = nextClipId_++;
    const juce::String trimmedSuggested = suggestedName.trim();
    if (trimmedSuggested.isNotEmpty())
    {
        clip->name = trimmedSuggested;
    }
    else
    {
        clip->name = juce::String("MIDI ") + juce::String(clip->id);
    }

    clip->startSamples = juce::jmax(std::int64_t{0}, startSamples);

    clip->timelineAnchorSamples = clip->startSamples;

    clip->pattern.timelineNotes = std::move(timelineNotes);
    clip->pattern.ticksPerQuarter = kDefaultExperimentalTicksPerQuarter;
    {
        // Clips always play at the project tempo; the MIDI file's own tempo events are ignored
        // (note ticks are musical positions, so bars/beats are preserved exactly).
        ProjectMusicalTime musicalTime;
        if (session_ != nullptr)
        {
            musicalTime = sanitizeProjectMusicalTime(session_->getProjectMusicalTime());
        }
        clip->pattern.bpm = musicalTime.bpm;
    }

    clip->laneStartFractionPermille = 0;
    clip->laneEndFractionPermille = 250;

    double sr = timelineSampleRate_;
    if (sr <= 0.0 || !std::isfinite(sr))
    {
        sr = 48000.0;
    }

    const std::int64_t tlen = timelinePatternLengthSamples(clip->pattern, sr);
    if (tlen > 0)
    {
        clip->lengthSamples = tlen;
    }
    clip->lengthSamples = juce::jmax<std::int64_t>(1, clip->lengthSamples);

    clip->midiRollVisibleStartSamples = 0;
    clip->midiRollSamplesPerPixel = 0.0;
    clip->midiRollFollowEnabled = true;

    const InstrumentMidiClipId outId = clip->id;
    clips_.push_back(std::move(clip));

    publishRenderSnapshot();
    sendChangeMessage();
    return outId;
}

InstrumentMidiClipId InstrumentTrackController::createEmptyTimelineMidiClipAtSamples(
    const std::int64_t startSamples)
{
    if (!trackActive_)
    {
        return 0;
    }

    ProjectMusicalTime musicalTime;
    if (session_ != nullptr)
    {
        musicalTime = sanitizeProjectMusicalTime(session_->getProjectMusicalTime());
    }

    auto clip = std::make_unique<InstrumentMidiClip>();
    clip->id = nextClipId_++;
    clip->name = juce::String("MIDI ") + juce::String(clip->id);
    clip->startSamples = juce::jmax(std::int64_t{ 0 }, startSamples);
    clip->timelineAnchorSamples = clip->startSamples;

    clip->pattern.timelineNotes.clear();
    clip->pattern.ticksPerQuarter = kDefaultExperimentalTicksPerQuarter;
    // Project tempo (not the 110 import fallback) so the piano-roll grid lines up with the arrangement ruler.
    clip->pattern.bpm = musicalTime.bpm;

    clip->laneStartFractionPermille = 0;
    clip->laneEndFractionPermille = 250;

    double sr = timelineSampleRate_;
    if (sr <= 0.0 || !std::isfinite(sr))
    {
        sr = 48000.0;
    }

    constexpr int kDefaultEmptyClipBars = 2;
    const double quartersPerBar = (double)musicalTime.numerator * 4.0 / (double)musicalTime.denominator;
    const double barSeconds = quartersPerBar * 60.0 / musicalTime.bpm;
    clip->lengthSamples = juce::jmax<std::int64_t>(
        1, (std::int64_t)std::llround((double)kDefaultEmptyClipBars * barSeconds * sr));

    clip->midiRollVisibleStartSamples = 0;
    clip->midiRollSamplesPerPixel = 0.0;
    clip->midiRollFollowEnabled = true;

    const InstrumentMidiClipId outId = clip->id;
    clips_.push_back(std::move(clip));

    publishRenderSnapshot();
    sendChangeMessage();
    return outId;
}

InstrumentMidiClipId InstrumentTrackController::appendRecordedTimelineMidiClip(ExperimentalMidiPattern pattern,
                                                                              const std::int64_t startSamples,
                                                                              const std::int64_t lengthSamples,
                                                                              juce::String name)
{
    if (!trackActive_)
    {
        return 0;
    }

    auto clip = std::make_unique<InstrumentMidiClip>();
    clip->id = nextClipId_++;
    const juce::String trimmed = name.trim();
    clip->name = trimmed.isNotEmpty() ? trimmed : (juce::String("MIDI ") + juce::String(clip->id));
    clip->startSamples = juce::jmax(std::int64_t{ 0 }, startSamples);
    clip->timelineAnchorSamples = clip->startSamples;
    // The take window IS the clip window (like an audio take): a short performance inside a long
    // take keeps its silence, and notes released at the stop boundary end exactly there.
    clip->lengthSamples = juce::jmax<std::int64_t>(1, lengthSamples);

    clip->pattern = std::move(pattern);
    if (clip->pattern.ticksPerQuarter <= 0)
    {
        clip->pattern.ticksPerQuarter = kDefaultExperimentalTicksPerQuarter;
    }
    if (!(clip->pattern.bpm > 0.0) || !std::isfinite(clip->pattern.bpm))
    {
        ProjectMusicalTime musicalTime;
        if (session_ != nullptr)
        {
            musicalTime = sanitizeProjectMusicalTime(session_->getProjectMusicalTime());
        }
        clip->pattern.bpm = musicalTime.bpm;
    }
    // Stored order is the ORD-1 tie-break for equal-time notes; the recorder appends in received
    // order, so a stable sort by start keeps "earlier received first" for equal ticks.
    std::stable_sort(clip->pattern.timelineNotes.begin(), clip->pattern.timelineNotes.end(),
                     [](const TimelineMidiNote& a, const TimelineMidiNote& b) {
                         return a.startTick < b.startTick;
                     });
    (void)midi_cc::normalizePoints(clip->pattern.ccPoints);
    (void)midi_pb::normalizePoints(clip->pattern.pitchBendPoints);

    clip->laneStartFractionPermille = 0;
    clip->laneEndFractionPermille = 250;
    clip->midiRollVisibleStartSamples = 0;
    clip->midiRollSamplesPerPixel = 0.0;
    clip->midiRollFollowEnabled = true;

    const InstrumentMidiClipId outId = clip->id;
    clips_.push_back(std::move(clip));

    publishRenderSnapshot();
    sendChangeMessage();
    return outId;
}

bool InstrumentTrackController::applyInstrumentMidiClipVisibleTrim(const InstrumentMidiClipId id,
                                                                   const std::int64_t newVisibleStartSamples,
                                                                   const std::int64_t newVisibleLengthSamples) noexcept
{
    InstrumentMidiClip* const c = getClipById(id);
    if (c == nullptr)
    {
        return false;
    }

#if !defined(NDEBUG)
    const std::int64_t anchorTrimInvariant = c->timelineAnchorSamples;
#endif

    constexpr std::int64_t kMinVisibleSpanSamples = 1;
    const std::int64_t ns = juce::jmax(std::int64_t{ 0 }, newVisibleStartSamples);
    const std::int64_t nl = juce::jmax(kMinVisibleSpanSamples, newVisibleLengthSamples);

    if (ns == c->startSamples && nl == c->lengthSamples)
    {
        return false;
    }

    c->startSamples = ns;
    c->lengthSamples = nl;
#if !defined(NDEBUG)
    jassert(c->timelineAnchorSamples == anchorTrimInvariant);
#endif
    publishRenderSnapshot();
    sendChangeMessage();
    return true;
}

namespace
{
    /// Divide one automation list at a scissors cut. Each stream keeps one neighbour across the cut
    /// when no point sits exactly on it: the left half needs the end of a ramp that crosses the cut,
    /// the right half needs the value to chase at its start. `points` must be sorted by time.
    template <typename Point, typename StreamKey, typename SampleOf>
    void divideAutomationAtCut(const std::vector<Point>& points,
                               std::vector<Point>& leftPoints,
                               std::vector<Point>& rightPoints,
                               const StreamKey& streamKey,
                               const SampleOf& sampleOf,
                               const std::int64_t cutSample)
    {
        std::map<int, std::size_t> lastBeforeCut;
        std::map<int, std::size_t> firstAfterCut;
        std::map<int, bool> pointOnCut;
        for (std::size_t i = 0; i < points.size(); ++i)
        {
            const std::int64_t sample = sampleOf(points[i]);
            const int key = streamKey(points[i]);
            if (sample < cutSample)
            {
                lastBeforeCut[key] = i;
            }
            else if (sample == cutSample)
            {
                pointOnCut[key] = true;
            }
            else
            {
                firstAfterCut.try_emplace(key, i);
            }
        }
        const auto isNeighbour = [&](const std::map<int, std::size_t>& neighbours, const std::size_t i, const int key) {
            const auto it = neighbours.find(key);
            return it != neighbours.end() && it->second == i && pointOnCut.count(key) == 0;
        };
        leftPoints.clear();
        rightPoints.clear();
        for (std::size_t i = 0; i < points.size(); ++i)
        {
            const std::int64_t sample = sampleOf(points[i]);
            const int key = streamKey(points[i]);
            if (sample <= cutSample || isNeighbour(firstAfterCut, i, key))
            {
                leftPoints.push_back(points[i]);
            }
            if (sample >= cutSample || isNeighbour(lastBeforeCut, i, key))
            {
                rightPoints.push_back(points[i]);
            }
        }
    }
}

bool InstrumentTrackController::splitInstrumentMidiClip(const InstrumentMidiClipId id,
                                                        const std::int64_t splitSamples) noexcept
{
    if (!trackActive_)
    {
        return false;
    }
    InstrumentMidiClip* const src = getClipById(id);
    if (src == nullptr || src->lengthSamples < 2)
    {
        return false;
    }
    const std::int64_t start = src->startSamples;
    const std::int64_t end = start + src->lengthSamples;
    if (splitSamples <= start || splitSamples >= end)
    {
        return false;
    }

    double sr = timelineSampleRate_;
    if (sr <= 0.0 || !std::isfinite(sr))
    {
        sr = 48000.0;
    }
    const double bpm = src->pattern.bpm > 0.0 ? src->pattern.bpm : 120.0;
    const int tpq = experimentalEffectiveTicksPerQuarter(src->pattern);
    const std::int64_t anchor = src->timelineAnchorSamples;

    InstrumentMidiClip right = *src;
    right.startSamples = splitSamples;
    right.lengthSamples = end - splitSamples;
    const ExperimentalMidiPattern whole = src->pattern;

    // Notes go to the half their note-on sounds in. A note across the cut ends there, so dragging
    // the left half back out cannot bring back anything that was cut away.
    src->pattern.timelineNotes.clear();
    right.pattern.timelineNotes.clear();
    for (TimelineMidiNote note : whole.timelineNotes)
    {
        const std::int64_t on = absoluteSampleForTimelineNote(anchor, note, whole, sr);
        if (on >= splitSamples)
        {
            right.pattern.timelineNotes.push_back(note);
            continue;
        }
        const std::int64_t toCut = splitSamples - on;
        if (ticksToRelativeSamples(note.durationTicks, bpm, tpq, sr) > toCut)
        {
            auto ticks = juce::jmax<std::int64_t>(1, (std::int64_t)((double)toCut / sr * (bpm / 60.0) * (double)tpq));
            while (ticks < note.durationTicks && ticksToRelativeSamples(ticks, bpm, tpq, sr) < toCut)
            {
                ++ticks;
            }
            note.durationTicks = juce::jmin(ticks, note.durationTicks);
        }
        src->pattern.timelineNotes.push_back(note);
    }
    divideAutomationAtCut(
        whole.ccPoints, src->pattern.ccPoints, right.pattern.ccPoints,
        [](const MidiCcPoint& p) { return (int)p.controller * 17 + (int)p.channel; },
        [&](const MidiCcPoint& p) { return anchor + ticksToRelativeSamples(p.startTick, bpm, tpq, sr); },
        splitSamples);
    divideAutomationAtCut(
        whole.pitchBendPoints, src->pattern.pitchBendPoints, right.pattern.pitchBendPoints,
        [](const MidiPitchBendPoint& p) { return (int)p.channel; },
        [&](const MidiPitchBendPoint& p) { return anchor + ticksToRelativeSamples(p.startTick, bpm, tpq, sr); },
        splitSamples);

    const std::int64_t oldLength = src->lengthSamples;
    src->lengthSamples = splitSamples - start;
    const std::vector<InstrumentMidiClipId> created = appendDeepCopiedInstrumentMidiClips(
        { right }, { { right.startSamples, right.timelineAnchorSamples } });
    if (created.size() != 1)
    {
        if (InstrumentMidiClip* const restored = getClipById(id))
        {
            restored->lengthSamples = oldLength;
            restored->pattern = whole;
        }
        return false;
    }
    replaceInstrumentMidiClipSelectionOrdered({ id, created.front() });
    return true;
}

std::int64_t InstrumentTrackController::latestClipEndSamples() const noexcept
{
    std::int64_t latest = 0;
    for (const auto& cp : clips_)
    {
        if (cp == nullptr)
        {
            continue;
        }
        const InstrumentMidiClip& c = *cp;
        latest = juce::jmax(latest, c.startSamples + juce::jmax<std::int64_t>(0, c.lengthSamples),
                            c.timelineAnchorSamples, c.midiRollVisibleStartSamples);
    }
    return latest;
}

bool InstrumentTrackController::applyInsertSilence(const insert_silence::Plan& plan) noexcept
{
    if (!trackActive_ || plan.lengthSamples <= 0 || plan.positionSamples < 0)
    {
        return false;
    }
    if (insert_silence::overflowsAfterInsert(latestClipEndSamples(), plan))
    {
        return false;
    }
    const std::int64_t P = plan.positionSamples;
    const std::int64_t shift = plan.lengthSamples;
    double sr = timelineSampleRate_;
    if (sr <= 0.0 || !std::isfinite(sr))
    {
        sr = 48000.0;
    }

    std::vector<std::unique_ptr<InstrumentMidiClip>> next;
    next.reserve(clips_.size() + 2);
    bool changed = false;
    // Existing clips are changed IN PLACE (same objects, same addresses): an open MIDI editor and
    // the roll hold pointers to them. Only the right part of a split is a new object.
    for (auto& cp : clips_)
    {
        if (cp == nullptr)
        {
            continue;
        }
        InstrumentMidiClip& clip = *cp;
        const std::int64_t S = clip.startSamples;
        const std::int64_t E = S + clip.lengthSamples;
        if (E <= P)
        {
            // Window entirely before the insert position: untouched (notes hidden after its end
            // stay hidden; the window does not move).
            next.push_back(std::move(cp));
            continue;
        }
        changed = true;
        if (S >= P)
        {
            // Window at or after P: the clip moves as a whole. Note ticks are anchor-relative, so
            // moving the anchor moves every note, CC and pitch-bend point exactly once.
            clip.startSamples += shift;
            clip.timelineAnchorSamples += shift;
            if (clip.midiRollSamplesPerPixel > 0.0)
            {
                // A saved editor viewport follows its clip (unset viewports stay unset).
                clip.midiRollVisibleStartSamples += shift;
            }
            next.push_back(std::move(cp));
            continue;
        }

        // Window crosses P: divide the content at P (left stays, right moves by L).
        const double bpm = clip.pattern.bpm > 0.0 ? clip.pattern.bpm : 120.0;
        const int tpq = experimentalEffectiveTicksPerQuarter(clip.pattern);
        const std::int64_t anchor = clip.timelineAnchorSamples;
        ExperimentalMidiPattern whole = clip.pattern;
        // The cut assumes time-sorted automation (every editor path keeps it normalized).
        (void)midi_cc::normalizePoints(whole.ccPoints);
        (void)midi_pb::normalizePoints(whole.pitchBendPoints);
        InstrumentMidiClip left = clip;
        InstrumentMidiClip right = clip;
        left.pattern.timelineNotes.clear();
        right.pattern.timelineNotes.clear();
        // Tick of the cut relative to the anchor, rounded DOWN: a resumed note starting there sits
        // at or just before the right clip's window start, so the bake restarts it exactly at P + L.
        const std::int64_t toCutFromAnchor = P - anchor;
        std::int64_t cutTick = toCutFromAnchor <= 0 ? 0
                                                    : (std::int64_t)((double)toCutFromAnchor / sr * (bpm / 60.0) * (double)tpq);
        while (cutTick > 0 && ticksToRelativeSamples(cutTick, bpm, tpq, sr) > toCutFromAnchor)
        {
            --cutTick;
        }
        while (ticksToRelativeSamples(cutTick + 1, bpm, tpq, sr) <= toCutFromAnchor)
        {
            ++cutTick;
        }
        for (TimelineMidiNote note : whole.timelineNotes)
        {
            const std::int64_t on = absoluteSampleForTimelineNote(anchor, note, whole, sr);
            if (on >= P)
            {
                right.pattern.timelineNotes.push_back(note);
                continue;
            }
            const std::int64_t toCut = P - on;
            const std::int64_t endTick = note.startTick + note.durationTicks;
            if (ticksToRelativeSamples(note.durationTicks, bpm, tpq, sr) > toCut)
            {
                // Sounding across P: the left part ends at P (scissors rounding) ...
                TimelineMidiNote head = note;
                auto ticks = juce::jmax<std::int64_t>(1, (std::int64_t)((double)toCut / sr * (bpm / 60.0) * (double)tpq));
                while (ticks < note.durationTicks && ticksToRelativeSamples(ticks, bpm, tpq, sr) < toCut)
                {
                    ++ticks;
                }
                head.durationTicks = juce::jmin(ticks, note.durationTicks);
                left.pattern.timelineNotes.push_back(head);
                // ... and the rest resumes as a new note after the gap (same pitch, velocity,
                // off-velocity and channel; a fresh uid; never selected).
                if (endTick > cutTick)
                {
                    TimelineMidiNote tail = note;
                    tail.startTick = juce::jmax(cutTick, note.startTick);
                    tail.durationTicks = endTick - tail.startTick;
                    tail.uid = 0;
                    tail.editorSelected = false;
                    ensureTimelineNoteUid(tail);
                    right.pattern.timelineNotes.push_back(tail);
                }
                continue;
            }
            left.pattern.timelineNotes.push_back(note);
        }
        divideAutomationAtCut(
            whole.ccPoints, left.pattern.ccPoints, right.pattern.ccPoints,
            [](const MidiCcPoint& p) { return (int)p.controller * 17 + (int)p.channel; },
            [&](const MidiCcPoint& p) { return anchor + ticksToRelativeSamples(p.startTick, bpm, tpq, sr); }, P);
        divideAutomationAtCut(
            whole.pitchBendPoints, left.pattern.pitchBendPoints, right.pattern.pitchBendPoints,
            [](const MidiPitchBendPoint& p) { return (int)p.channel; },
            [&](const MidiPitchBendPoint& p) { return anchor + ticksToRelativeSamples(p.startTick, bpm, tpq, sr); }, P);

        left.lengthSamples = P - S;
        right.id = nextClipId_++;
        right.startSamples = P + shift;
        right.lengthSamples = E - P;
        right.timelineAnchorSamples = anchor + shift;
        if (right.midiRollSamplesPerPixel > 0.0)
        {
            right.midiRollVisibleStartSamples += shift;
        }
        clip = std::move(left);
        next.push_back(std::move(cp));
        next.push_back(std::make_unique<InstrumentMidiClip>(std::move(right))); // directly above the left part: the stack order is kept
    }
    clips_ = std::move(next); // every clip was moved into `next`, changed or not
    if (!changed)
    {
        return true;
    }
    publishRenderSnapshot();
    sendChangeMessage();
    return true;
}

bool InstrumentTrackController::renameInstrumentMidiClip(const InstrumentMidiClipId id,
                                                         juce::String newName) noexcept
{
    InstrumentMidiClip* const c = getClipById(id);
    if (c == nullptr)
    {
        return false;
    }
    const juce::String trimmed = newName.trim();
    if (trimmed.isEmpty() || trimmed == c->name)
    {
        return false;
    }
    c->name = trimmed;
    sendChangeMessage();
    return true;
}

std::int64_t InstrumentTrackController::clampInstrumentMidiClipMoveDeltaForCurrentSelection(
    const std::int64_t deltaSamples) const noexcept
{
    if (deltaSamples == 0 || selectedClipIds_.empty())
    {
        return 0;
    }

    std::int64_t minStart = std::numeric_limits<std::int64_t>::max();
    for (const InstrumentMidiClipId id : selectedClipIds_)
    {
        const InstrumentMidiClip* const c = getClipById(id);
        if (c != nullptr)
        {
            minStart = juce::jmin(minStart, c->startSamples);
        }
    }

    if (minStart == std::numeric_limits<std::int64_t>::max())
    {
        return 0;
    }

    return juce::jmax(deltaSamples, -minStart);
}

bool InstrumentTrackController::shiftInstrumentMidiClipsByDelta(
    const std::vector<InstrumentMidiClipId>& ids,
    const std::int64_t deltaSamples) noexcept
{
    if (!trackActive_ || ids.empty())
    {
        return false;
    }
    for (const InstrumentMidiClipId id : ids)
    {
        const InstrumentMidiClip* const c = getClipById(id);
        if (c == nullptr || c->startSamples + deltaSamples < 0)
        {
            return false;
        }
    }
    if (deltaSamples == 0)
    {
        return true;
    }
    for (const InstrumentMidiClipId id : ids)
    {
        InstrumentMidiClip* const c = getClipById(id);
        c->startSamples += deltaSamples;
        c->timelineAnchorSamples += deltaSamples;
    }
    promoteMovedClipsFreeOfOverlapToTop(ids);
    publishRenderSnapshot();
    sendChangeMessage();
    return true;
}

bool InstrumentTrackController::moveSelectedInstrumentMidiClipsByDeltaSamples(const std::int64_t deltaSamples) noexcept
{
    const std::int64_t d = clampInstrumentMidiClipMoveDeltaForCurrentSelection(deltaSamples);
    if (d == 0)
    {
        return false;
    }

    bool any = false;
    for (const InstrumentMidiClipId id : selectedClipIds_)
    {
        InstrumentMidiClip* const c = getClipById(id);
        if (c == nullptr)
        {
            continue;
        }
        const std::int64_t ns = c->startSamples + d;
        if (ns != c->startSamples)
        {
            c->startSamples = ns;
            c->timelineAnchorSamples += d;
            any = true;
        }
    }

    if (!any)
    {
        return false;
    }

    promoteMovedClipsFreeOfOverlapToTop(selectedClipIds_);
    publishRenderSnapshot();
    sendChangeMessage();
    return true;
}

void InstrumentTrackController::promoteMovedClipsFreeOfOverlapToTop(const std::vector<InstrumentMidiClipId>& movedIds) noexcept
{
    // Audio lanes' committed-move rule (SessionSnapshot::withClipMoved): a moved clip that no longer
    // overlaps any other clip of the track becomes the newest (topmost) layer; a clip that still
    // overlaps keeps its layer, so dragging a lower take across the stack never silently makes it
    // win. Moved clips are visited in their current stack order so their relative order survives.
    std::vector<InstrumentMidiClipId> inStackOrder;
    for (const auto& cptr : clips_)
    {
        if (cptr != nullptr
            && std::find(movedIds.begin(), movedIds.end(), cptr->id) != movedIds.end())
        {
            inStackOrder.push_back(cptr->id);
        }
    }
    for (const InstrumentMidiClipId id : inStackOrder)
    {
        const auto it = std::find_if(clips_.begin(), clips_.end(),
                                     [id](const std::unique_ptr<InstrumentMidiClip>& p) {
                                         return p != nullptr && p->id == id;
                                     });
        if (it == clips_.end() || (*it)->lengthSamples <= 0)
        {
            continue;
        }
        const std::int64_t m0 = (*it)->startSamples;
        const std::int64_t m1 = m0 + (*it)->lengthSamples;
        bool overlapsOther = false;
        for (const auto& other : clips_)
        {
            if (other == nullptr || other->id == id || other->lengthSamples <= 0)
            {
                continue;
            }
            const std::int64_t o0 = other->startSamples;
            const std::int64_t o1 = o0 + other->lengthSamples;
            if (m0 < o1 && o0 < m1)
            {
                overlapsOther = true;
                break;
            }
        }
        if (!overlapsOther && it + 1 != clips_.end())
        {
            std::unique_ptr<InstrumentMidiClip> promoted = std::move(*it);
            clips_.erase(it);
            clips_.push_back(std::move(promoted));
        }
    }
}

bool InstrumentTrackController::removeInstrumentMidiClipsByIds(const std::vector<InstrumentMidiClipId>& ids) noexcept
{
    if (!trackActive_ || ids.empty())
    {
        return false;
    }
    std::unordered_set<InstrumentMidiClipId> kill(ids.begin(), ids.end());
    const auto beforeSize = clips_.size();
    clips_.erase(
        std::remove_if(
            clips_.begin(),
            clips_.end(),
            [&](const std::unique_ptr<InstrumentMidiClip>& p) {
                return p != nullptr && kill.count(p->id) > 0;
            }),
        clips_.end());
    if (clips_.size() == beforeSize)
    {
        return false;
    }
    pruneInstrumentMidiClipSelectionToExistingClips();
    publishRenderSnapshot();
    sendChangeMessage();
    return true;
}

std::vector<InstrumentMidiClipId> InstrumentTrackController::appendDeepCopiedInstrumentMidiClips(
    const std::vector<InstrumentMidiClip>& snapshotsInOrder,
    const std::vector<std::pair<std::int64_t, std::int64_t>>& startAndAnchorsInOrder) noexcept
{
    if (!trackActive_ || snapshotsInOrder.size() != startAndAnchorsInOrder.size()
        || snapshotsInOrder.empty())
    {
        return {};
    }
    std::vector<InstrumentMidiClipId> out;
    out.reserve(snapshotsInOrder.size());
    for (std::size_t i = 0; i < snapshotsInOrder.size(); ++i)
    {
        const InstrumentMidiClip& src = snapshotsInOrder[i];
        const std::int64_t newStart = startAndAnchorsInOrder[i].first;
        const std::int64_t newAnchor = startAndAnchorsInOrder[i].second;
        auto clip = std::make_unique<InstrumentMidiClip>(src);
        clip->id = nextClipId_++;
        clip->startSamples = juce::jmax(std::int64_t{ 0 }, newStart);
        clip->timelineAnchorSamples = newAnchor;
        clip->midiRollVisibleStartSamples = 0;
        clip->midiRollSamplesPerPixel = 0.0;
        clip->midiRollFollowEnabled = true;
        const InstrumentMidiClipId nid = clip->id;
        clips_.push_back(std::move(clip));
        out.push_back(nid);
    }
    publishRenderSnapshot();
    sendChangeMessage();
    return out;
}

InstrumentMidiClipId InstrumentTrackController::replaceInstrumentMidiClipsWithMergedClip(
    const std::vector<InstrumentMidiClipId>& ids,
    InstrumentMidiClip merged,
    const std::size_t insertIndexAfterRemoval) noexcept
{
    if (!trackActive_ || ids.empty())
    {
        return 0;
    }
    const std::unordered_set<InstrumentMidiClipId> kill(ids.begin(), ids.end());
    for (const InstrumentMidiClipId id : kill)
    {
        if (getClipById(id) == nullptr)
        {
            return 0;
        }
    }
    clips_.erase(std::remove_if(clips_.begin(),
                                clips_.end(),
                                [&](const std::unique_ptr<InstrumentMidiClip>& p) {
                                    return p != nullptr && kill.count(p->id) > 0;
                                }),
                 clips_.end());
    auto clip = std::make_unique<InstrumentMidiClip>(std::move(merged));
    clip->id = nextClipId_++;
    for (auto& n : clip->pattern.timelineNotes)
    {
        n.uid = 0;
        n.editorSelected = false;
        ensureTimelineNoteUid(n);
    }
    const InstrumentMidiClipId nid = clip->id;
    const std::size_t at = juce::jmin(insertIndexAfterRemoval, clips_.size());
    clips_.insert(clips_.begin() + (std::ptrdiff_t)at, std::move(clip));
    selectedClipIds_ = { nid };
    publishRenderSnapshot();
    sendChangeMessage();
    return nid;
}

void InstrumentTrackController::replaceInstrumentMidiClipSelectionOrdered(
    std::vector<InstrumentMidiClipId> orderedIds) noexcept
{
    orderedIds.erase(
        std::remove_if(
            orderedIds.begin(),
            orderedIds.end(),
            [](const InstrumentMidiClipId id) noexcept { return id == 0; }),
        orderedIds.end());
    if (orderedIds.empty())
    {
        clearClipSelection();
        return;
    }
    selectedClipIds_ = std::move(orderedIds);
    pruneInstrumentMidiClipSelectionToExistingClips();
    sendChangeMessage();
}

void InstrumentTrackController::publishRenderSnapshot()
{
    auto snap = std::make_shared<InstrumentTrackRenderSnapshot>();
    snap->revision = nextSnapshotRevision_++;
    // MIDI output channel is resolved here, once per publish, and baked into every event below.
    // Doing it on the [Message thread] rather than at dispatch means the audio thread needs no
    // session lookup, and note-offs, the pending-off queue and offline mixdown all inherit the
    // remap for free because they consume these same events.
    snap->midiChannel = kTrackMidiOutputChannelAny;
    if (session_ != nullptr && experimentalDomainTrackId_ != kInvalidTrackId)
    {
        if (const auto sessionSnap = session_->loadSessionSnapshotForAudioThread())
        {
            const int tIdx = sessionSnap->findTrackIndexById(experimentalDomainTrackId_);
            if (tIdx >= 0)
            {
                snap->midiChannel = sessionSnap->getTrack(tIdx).getMidiOutputChannel();
            }
        }
    }
    const int forcedMidiChannel = snap->midiChannel;
    double sr = timelineSampleRate_;
    if (sr <= 0.0 || !std::isfinite(sr))
    {
        sr = 48000.0;
    }
    snap->gateSamples = juce::jmax(1, (int)std::llround(0.001 * 100.0 * sr));
    // TRACK-state gate only (active / power / mute). Host readiness deliberately does NOT live in
    // the snapshot: the engine resolves the delivery host PER BLOCK (Primary, or the Secondary
    // when it is the transport source — steering §17), so `audioThread_scheduleTransportMidiForSegment`
    // checks `host.acceptsTransportMidi()` on the host it actually delivers to. Gating on this
    // controller's own (Primary) host here silenced the destination's OWN clips whenever the
    // Primary was missing even though the loaded Secondary was the active transport host —
    // while plugin-less routed MIDI sources (no host of their own) kept sounding.
    snap->playbackEnabled = trackActive_ && powerOn_ && !muted_;
    snap->playbackEnabledIgnoringMute = trackActive_ && powerOn_;

    std::vector<const InstrumentMidiClip*> clipStack;
    clipStack.reserve(clips_.size());
    for (const auto& cptr : clips_)
    {
        clipStack.push_back(cptr.get());
    }
    bakeLayeredClipEvents(clipStack, sr, forcedMidiChannel, *snap);
    publishBakedRenderSnapshot(std::move(snap));
}

void InstrumentTrackController::bakeLayeredClipEvents(const std::vector<const InstrumentMidiClip*>& clipsBottomToTop,
                                                      const double sr,
                                                      const int forcedMidiChannel,
                                                      InstrumentTrackRenderSnapshot& outSnap)
{
    InstrumentTrackRenderSnapshot* const snap = &outSnap;
    // ---- Layering (MidiLayeredRenderBake.h): the clip stack is `clips_` in stored order, last =
    // topmost. Each clip's audible spans are its window minus the windows of the clips above it;
    // everything below is cut to those spans. The proxy sequencer mirrors this bake line for line
    // (ProxyOfflineSequencer.h) — change both together. ----
    std::vector<const InstrumentMidiClip*> stack; // bottom → top, positive-length clips only
    std::vector<midi_layer_bake::ClipWindow> windows;
    for (const InstrumentMidiClip* cptr : clipsBottomToTop)
    {
        if (cptr != nullptr && cptr->lengthSamples > 0)
        {
            stack.push_back(cptr);
            windows.push_back({ cptr->startSamples, cptr->startSamples + cptr->lengthSamples });
        }
    }
    const std::vector<std::vector<midi_layer_bake::SampleSpan>> audible
        = midi_layer_bake::audibleSpansPerClip(windows);

    for (std::size_t ci = 0; ci < stack.size(); ++ci)
    {
        const InstrumentMidiClip& clip = *stack[ci];
        const std::vector<midi_layer_bake::SampleSpan>& spans = audible[ci];
        InstrumentClipRenderPlan plan;
        plan.startSamples = windows[ci].start;
        plan.endSamplesExclusive = windows[ci].endExclusive;
        plan.audibleSpans = spans;

        // Notes: stored order first (ORD-1 tie-break), cut into audible segments. A segment that
        // starts after the note's own start is a resumed note: new Note On, same channel / velocity.
        std::vector<InstrumentNoteRenderEvent> clipNotes;
        if (!spans.empty())
        {
            const double bpm = clip.pattern.bpm > 0.0 ? clip.pattern.bpm : 120.0;
            const int tpq = experimentalEffectiveTicksPerQuarter(clip.pattern);
            for (const auto& tn : clip.pattern.timelineNotes)
            {
                const std::int64_t on = absoluteSampleForTimelineNote(clip.timelineAnchorSamples, tn, clip.pattern, sr);
                if (on < plan.startSamples || on >= plan.endSamplesExclusive)
                {
                    continue; // a note starting outside its own clip window is not played (unchanged rule)
                }
                const std::int64_t durSam =
                    ticksToRelativeSamples(juce::jmax<std::int64_t>(1, tn.durationTicks), bpm, tpq, sr);
                std::int64_t off = on + juce::jmax<std::int64_t>(1, durSam);
                off = juce::jmin(off, plan.endSamplesExclusive);
                if (off <= on)
                {
                    off = on + 1;
                }
                InstrumentNoteRenderEvent proto;
                proto.midiNote = (std::uint8_t)juce::jlimit(0, 127, tn.midiNote);
                proto.velocity = (std::uint8_t)juce::jlimit(1, 127, tn.velocity);
                proto.offVelocity = (std::uint8_t)sanitizeMidiNoteOffVelocity(tn.offVelocity);
                proto.midiChannel = (std::uint8_t)(forcedMidiChannel == kTrackMidiOutputChannelAny
                                                       ? juce::jlimit(1, 16, (int)tn.channel)
                                                       : forcedMidiChannel);
                midi_layer_bake::forEachAudibleNoteSegment(on, off, spans,
                    [&](const std::int64_t segOn, const std::int64_t segOff) {
                        InstrumentNoteRenderEvent ev = proto;
                        ev.absSample = segOn;
                        ev.noteOffAbsSample = segOff;
                        clipNotes.push_back(ev);
                    });
            }
        }
        // ORD-1 (steering §8.3, HR-10): stable sort so STORED ORDER is the documented tie-break
        // for equal-time notes within a clip; the merged list below keeps stack order for equal
        // samples across clips (audible spans of different clips never share an instant, so that
        // case only arises at a span boundary where the lower clip's segment ENDS as the upper
        // clip's note starts — processed earlier by the scheduler because its Note On is earlier).
        std::stable_sort(clipNotes.begin(), clipNotes.end(), [](const InstrumentNoteRenderEvent& a,
                                                                const InstrumentNoteRenderEvent& b) {
            return a.absSample < b.absSample;
        });
        plan.noteSegments = (int)clipNotes.size();
        snap->notes.insert(snap->notes.end(), clipNotes.begin(), clipNotes.end());
        snap->clips.push_back(std::move(plan));
    }
    std::stable_sort(snap->notes.begin(), snap->notes.end(), [](const InstrumentNoteRenderEvent& a,
                                                                const InstrumentNoteRenderEvent& b) {
        return a.absSample < b.absSample;
    });

    // Stage D: bake CC automation into per-(controller, effective channel) streams. The evaluator
    // (`midi_cc::collectCcEventsInTickRange`) emits a bounded set — endpoints plus one event per
    // crossed integer inside Linear segments — so the audio thread only ever walks discrete,
    // pre-sorted events. Layering: each clip's events are delivered only inside its audible spans
    // and its current value is restated at every span start (the chase when the winning clip
    // changes); the clip's own audible end keeps the events placed exactly there (pedal release
    // of a recorded take). Clips are visited bottom → top, so at a touching boundary the upper
    // clip's value is appended last and wins (deterministic "last delivered value wins").
    {
        const auto findOrAddStream = [&snap](const int controller, const int effCh)
            -> InstrumentCcRenderStream& {
            for (auto& s : snap->ccStreams)
            {
                if ((int)s.controller == controller && (int)s.midiChannel == effCh)
                {
                    return s;
                }
            }
            InstrumentCcRenderStream ns;
            ns.controller = (std::uint8_t)controller;
            ns.midiChannel = (std::uint8_t)effCh;
            snap->ccStreams.push_back(std::move(ns));
            return snap->ccStreams.back();
        };
        for (std::size_t ci = 0; ci < stack.size(); ++ci)
        {
            const InstrumentMidiClip& clip = *stack[ci];
            if (clip.pattern.ccPoints.empty() || audible[ci].empty())
            {
                continue;
            }
            const double bpm = clip.pattern.bpm > 0.0 ? clip.pattern.bpm : 120.0;
            const int tpq = experimentalEffectiveTicksPerQuarter(clip.pattern);
            std::vector<MidiCcPoint> pts = clip.pattern.ccPoints;
            (void)midi_cc::normalizePoints(pts); // defensive: editors keep this normalized already
            std::int64_t lastTick = 0;
            for (const auto& p : pts)
            {
                lastTick = juce::jmax(lastTick, p.startTick);
            }
            for (const auto& key : midi_cc::distinctStreams(pts))
            {
                std::vector<midi_cc::MidiCcEvent> evs;
                midi_cc::collectCcEventsInTickRange(pts, key.controller, key.channel, 0,
                                                    lastTick + 1, std::nullopt, evs);
                std::vector<midi_layer_bake::StreamEvent> clipEvents;
                clipEvents.reserve(evs.size());
                for (const auto& e : evs)
                {
                    clipEvents.push_back({ clip.timelineAnchorSamples + ticksToRelativeSamples(e.tick, bpm, tpq, sr),
                                           (int)e.value });
                }
                std::stable_sort(clipEvents.begin(), clipEvents.end(),
                                 [](const midi_layer_bake::StreamEvent& a, const midi_layer_bake::StreamEvent& b) {
                                     return a.absSample < b.absSample;
                                 });
                std::vector<midi_layer_bake::StreamEvent> audibleEvents
                    = midi_layer_bake::restrictStreamToAudibleSpans(clipEvents, audible[ci], windows[ci].endExclusive);
                if ((int)key.controller == 64)
                {
                    midi_layer_bake::appendSustainReleaseAtOwnAudibleEnd(
                        audibleEvents, audible[ci], windows[ci].endExclusive);
                }
                const int effCh = midi_channel_diag::effectiveChannel(key.channel, forcedMidiChannel);
                auto& stream = findOrAddStream(key.controller, effCh);
                for (const auto& e : audibleEvents)
                {
                    InstrumentCcRenderEvent rev;
                    rev.absSample = e.absSample;
                    rev.controller = (std::uint8_t)key.controller;
                    rev.value = (std::uint8_t)juce::jlimit(0, 127, e.value);
                    stream.events.push_back(rev);
                }
            }
        }
        for (auto& s : snap->ccStreams)
        {
            std::stable_sort(s.events.begin(), s.events.end(),
                             [](const InstrumentCcRenderEvent& a, const InstrumentCcRenderEvent& b) {
                                 return a.absSample < b.absSample;
                             });
        }
        std::stable_sort(snap->ccStreams.begin(), snap->ccStreams.end(),
                         [](const InstrumentCcRenderStream& a, const InstrumentCcRenderStream& b) {
                             return a.controller != b.controller ? a.controller < b.controller
                                                                 : a.midiChannel < b.midiChannel;
                         });
    }

    // Live-recording slice: pitch bend baked exactly like CC — one stream per effective channel,
    // recorded values verbatim (no interpolation), the same layering / chase rule.
    {
        const auto findOrAddStream = [&snap](const int effCh) -> InstrumentPitchBendRenderStream& {
            for (auto& s : snap->pitchBendStreams)
            {
                if ((int)s.midiChannel == effCh)
                {
                    return s;
                }
            }
            InstrumentPitchBendRenderStream ns;
            ns.midiChannel = (std::uint8_t)effCh;
            snap->pitchBendStreams.push_back(std::move(ns));
            return snap->pitchBendStreams.back();
        };
        for (std::size_t ci = 0; ci < stack.size(); ++ci)
        {
            const InstrumentMidiClip& clip = *stack[ci];
            if (clip.pattern.pitchBendPoints.empty() || audible[ci].empty())
            {
                continue;
            }
            const double bpm = clip.pattern.bpm > 0.0 ? clip.pattern.bpm : 120.0;
            const int tpq = experimentalEffectiveTicksPerQuarter(clip.pattern);
            std::vector<MidiPitchBendPoint> pts = clip.pattern.pitchBendPoints;
            (void)midi_pb::normalizePoints(pts); // defensive: kept normalized by every writer
            // Per native channel (the stream key before the output remap).
            for (int nativeCh = 1; nativeCh <= 16; ++nativeCh)
            {
                std::vector<midi_layer_bake::StreamEvent> clipEvents;
                for (const auto& p : pts)
                {
                    if ((int)p.channel == nativeCh)
                    {
                        clipEvents.push_back({ clip.timelineAnchorSamples + ticksToRelativeSamples(p.startTick, bpm, tpq, sr),
                                               p.value });
                    }
                }
                if (clipEvents.empty())
                {
                    continue;
                }
                std::stable_sort(clipEvents.begin(), clipEvents.end(),
                                 [](const midi_layer_bake::StreamEvent& a, const midi_layer_bake::StreamEvent& b) {
                                     return a.absSample < b.absSample;
                                 });
                const std::vector<midi_layer_bake::StreamEvent> audibleEvents
                    = midi_layer_bake::restrictStreamToAudibleSpans(clipEvents, audible[ci], windows[ci].endExclusive);
                const int effCh = midi_channel_diag::effectiveChannel(nativeCh, forcedMidiChannel);
                auto& stream = findOrAddStream(effCh);
                for (const auto& e : audibleEvents)
                {
                    InstrumentPitchBendRenderEvent rev;
                    rev.absSample = e.absSample;
                    rev.value = e.value;
                    stream.events.push_back(rev);
                }
            }
        }
        for (auto& s : snap->pitchBendStreams)
        {
            std::stable_sort(s.events.begin(), s.events.end(),
                             [](const InstrumentPitchBendRenderEvent& a, const InstrumentPitchBendRenderEvent& b) {
                                 return a.absSample < b.absSample;
                             });
        }
        std::stable_sort(snap->pitchBendStreams.begin(), snap->pitchBendStreams.end(),
                         [](const InstrumentPitchBendRenderStream& a, const InstrumentPitchBendRenderStream& b) {
                             return a.midiChannel < b.midiChannel;
                         });
    }
}

void InstrumentTrackController::publishBakedRenderSnapshot(std::shared_ptr<InstrumentTrackRenderSnapshot> snap)
{
    std::int64_t arrangeMinSample = 0;
    std::int64_t arrangeMaxExclusive = -1;
    const int routedNoteRows = (int)snap->notes.size();
    if (!snap->clips.empty())
    {
        arrangeMinSample = std::numeric_limits<std::int64_t>::max();
        arrangeMaxExclusive = std::numeric_limits<std::int64_t>::min();
        for (const auto& pl : snap->clips)
        {
            arrangeMinSample = juce::jmin(arrangeMinSample, pl.startSamples);
            arrangeMaxExclusive = juce::jmax(arrangeMaxExclusive, pl.endSamplesExclusive);
        }
    }

    juce::String routingRenderFp;
    routingRenderFp << juce::String(static_cast<juce::int64>(static_cast<std::int64_t>(experimentalDomainTrackId_)))
                    << '|' << juce::String(trackActive_ ? 1 : 0) << '|' << juce::String(powerOn_ ? 1 : 0)
                    << '|' << juce::String(muted_ ? 1 : 0) << '|' << juce::String(instrumentLoaded_ ? 1 : 0) << '|'
                    << juce::String((host_ != nullptr && host_->hasInstrument()) ? 1 : 0) << '|'
                    << juce::String(snap->playbackEnabled ? 1 : 0) << '|'
                    << juce::String(static_cast<int>(snap->clips.size()));

    routingRenderFp << '|' << juce::String(static_cast<juce::int64>(
                              static_cast<std::int64_t>(arrangeMinSample)))
                    << '|' << juce::String(static_cast<juce::int64>(
                               static_cast<std::int64_t>(arrangeMaxExclusive)))
                    << '|' << juce::String(routedNoteRows);

    if (routingRenderFp != lastExperimentalPlaybackRoutingRenderFingerprint_)
    {
        lastExperimentalPlaybackRoutingRenderFingerprint_ = routingRenderFp;
#if MINIDAW_DIAG_PLAYBACK_ROUTING
        const juce::String arrangeSpan
            = snap->clips.empty()
                  ? juce::String("plansEmpty=1")
                  : juce::String("timelineRange=[")
                        + juce::String(static_cast<juce::int64>(std::int64_t(arrangeMinSample)))
                        + juce::String(",")
                        + juce::String(static_cast<juce::int64>(std::int64_t(arrangeMaxExclusive)))
                        + juce::String(")");

        // Off-velocity audit aid: how many scheduled note ends will carry a non-default release
        // velocity (the value the audio thread puts into `MidiMessage::noteOff`).
        int nonDefaultOffVelocityNotes = 0;
        for (const auto& ev : snap->notes)
        {
            if ((int)ev.offVelocity != kDefaultMidiNoteOffVelocity)
            {
                ++nonDefaultOffVelocityNotes;
            }
        }

        appendExperimentalPlaybackRoutingLogLine(
            juce::String("instrument-render-snapshot: tid=")
            + juce::String(static_cast<juce::int64>(static_cast<std::int64_t>(experimentalDomainTrackId_)))
            + juce::String(" active=") + juce::String(trackActive_ ? "yes" : "no")
            + juce::String(" powerOn=") + juce::String(powerOn_ ? "yes" : "no")
            + juce::String(" muted=") + juce::String(muted_ ? "yes" : "no")
            + juce::String(" instrumentLoaded=") + juce::String(instrumentLoaded_ ? "yes" : "no")
            + juce::String(" hostHasInstrument=")
            + juce::String((host_ != nullptr && host_->hasInstrument()) ? "yes" : "no")
            + juce::String(" playbackEnabled=") + juce::String(snap->playbackEnabled ? "yes" : "no")
            + juce::String(" clipPlans=") + juce::String(static_cast<int>(snap->clips.size()))
            + juce::String(" noteEventsTotal=") + juce::String(routedNoteRows)
            + juce::String(" nonDefaultOffVelocityNotes=") + juce::String(nonDefaultOffVelocityNotes)
            + juce::String(" ") + arrangeSpan);
#endif
    }

    std::atomic_store_explicit(&renderSnapshot_, std::shared_ptr<const InstrumentTrackRenderSnapshot>(std::move(snap)),
                               std::memory_order_release);
}

void InstrumentTrackController::audioThread_releaseTransportOwnedSustain(ExperimentalInstrumentHost& host,
                                                                         const int offsetInDevice) noexcept
{
    const std::uint16_t mask = rtTransportSustainMask_;
    rtTransportSustainMask_ = 0;
    if (mask == 0)
    {
        return;
    }
    for (int ch = 1; ch <= 16; ++ch)
    {
        if ((mask & (std::uint16_t)(1u << (ch - 1))) == 0)
        {
            continue;
        }
        host.audioThread_addMidiEventForCurrentBlock(offsetInDevice,
                                                     juce::MidiMessage::controllerEvent(ch, 64, 0));
    }
}

void InstrumentTrackController::audioThread_flushTransportMidi(ExperimentalInstrumentHost& host,
                                                               const int offsetInDevice,
                                                               const int deviceBlockNumSamples) noexcept
{
    if (deviceBlockNumSamples <= 0)
    {
        rtPendingOffCount_ = 0;
        rtLastSegEndTimeline_ = -1;
        rtTransportSustainMask_ = 0;
        return;
    }
    const int off0 = juce::jlimit(0, deviceBlockNumSamples - 1, offsetInDevice);
    for (int i = 0; i < rtPendingOffCount_; ++i)
    {
        const auto& p = rtPendingOffs_[(size_t)i];
        const int c = juce::jlimit(1, 16, p.midiChannel);
        host.audioThread_addMidiEventForCurrentBlock(
            off0, juce::MidiMessage::noteOff(c, p.midiNote, (juce::uint8)juce::jlimit(0, 127, p.offVelocity)));
    }
    rtPendingOffCount_ = 0;
    rtLastSegEndTimeline_ = -1;
    // Pedal-up after the note-offs so a sustain-held transport note actually releases. No All
    // Notes Off: that would also end a live note on the same instrument.
    audioThread_releaseTransportOwnedSustain(host, off0);
    rtCcLastSentValue_.fill(-1);
    rtPitchBendLastSentValue_.fill(-1);
}

void InstrumentTrackController::audioThread_flushPendingTransportOffsInto(
    ExperimentalInstrumentHost& host,
    const int offsetInDevice,
    const int deviceBlockNumSamples) noexcept
{
    if (deviceBlockNumSamples <= 0)
    {
        rtPendingOffCount_ = 0;
        rtLastSegEndTimeline_ = -1;
        rtTransportSustainMask_ = 0;
        return;
    }
    const int off0 = juce::jlimit(0, deviceBlockNumSamples - 1, offsetInDevice);
    for (int i = 0; i < rtPendingOffCount_; ++i)
    {
        const auto& p = rtPendingOffs_[(size_t)i];
        const int c = juce::jlimit(1, 16, p.midiChannel);
        host.audioThread_addMidiEventForCurrentBlock(
            off0, juce::MidiMessage::noteOff(c, p.midiNote, (juce::uint8)juce::jlimit(0, 127, p.offVelocity)));
    }
    rtPendingOffCount_ = 0;
    rtLastSegEndTimeline_ = -1;
    // This source's pedal only. Other MIDI sources on the same destination are not all-notes-off'd.
    audioThread_releaseTransportOwnedSustain(host, off0);
    rtCcLastSentValue_.fill(-1);
    rtPitchBendLastSentValue_.fill(-1);
}

void InstrumentTrackController::audioThread_scheduleTransportMidiForSegment(
    ExperimentalInstrumentHost& host,
    const std::int64_t timelineSegStart,
    const int segNumSamples,
    const int bufferOffsetInDevice,
    const bool forceDiscontinuity,
    const int deviceBlockNumSamples,
    int* outMidiEventsEmitted,
    const bool soloSuppressNewEvents,
    const bool soloForceAudibleOverridesMute) noexcept
{
    if (segNumSamples <= 0 || deviceBlockNumSamples <= 0)
    {
        return;
    }

    const auto emitCounted = [&](const int offset, const juce::MidiMessage& message) noexcept {
        host.audioThread_addMidiEventForCurrentBlock(offset, message);
        if (outMidiEventsEmitted != nullptr)
        {
            ++(*outMidiEventsEmitted);
        }
    };

    const auto snap = std::atomic_load_explicit(&renderSnapshot_, std::memory_order_acquire);
    if (snap == nullptr)
    {
        return;
    }

    const int off0 = juce::jlimit(0, deviceBlockNumSamples - 1, bufferOffsetInDevice);
    const std::int64_t segEnd = timelineSegStart + static_cast<std::int64_t>(segNumSamples);

    const bool revBump = (snap->revision != rtLastSnapshotRevision_);
    if (revBump)
    {
        rtLastSnapshotRevision_ = snap->revision;
        // Stream slots are parallel to the (new) snapshot's stream list: forget delivery state so
        // every stream re-chases against the republished curve.
        rtCcLastSentValue_.fill(-1);
        rtPitchBendLastSentValue_.fill(-1);
    }

    const bool gap = (rtLastSegEndTimeline_ >= 0 && timelineSegStart != rtLastSegEndTimeline_);
    // P2: a transport-host swap (Primary/proxy <-> Secondary) invalidates per-host delivery
    // memory — treat the first segment after the swap as a discontinuity so CC state is chased
    // into the newly active host (notes are never chased, matching transport-start semantics).
    const bool hostSwapChase = rtForceTransportChaseOnce_.exchange(false, std::memory_order_acq_rel);
    if (hostSwapChase)
    {
        // The dedup memory tracks what the OLD host received — the new host has seen nothing.
        rtCcLastSentValue_.fill(-1);
        rtPitchBendLastSentValue_.fill(-1);
    }
    // Solo gating transition (ON or OFF) = discontinuity: suppression turning ON flushes this
    // source's pending note-offs at once (no hanging notes, no leak of its remaining tail into
    // the soloed picture); turning OFF re-chases CC state so resumed delivery is consistent.
    const bool soloGateChanged = (soloSuppressNewEvents != rtLastSoloSuppressNewEvents_)
                                 || (soloForceAudibleOverridesMute != rtLastSoloForceAudible_);
    rtLastSoloSuppressNewEvents_ = soloSuppressNewEvents;
    rtLastSoloForceAudible_ = soloForceAudibleOverridesMute;
    if (soloGateChanged)
    {
        rtCcLastSentValue_.fill(-1);
        rtPitchBendLastSentValue_.fill(-1);
    }
    const bool discontinuity = forceDiscontinuity || revBump || gap || hostSwapChase || soloGateChanged;

    if (discontinuity)
    {
        for (int i = 0; i < rtPendingOffCount_; ++i)
        {
            const auto& p = rtPendingOffs_[(size_t)i];
            const int c = juce::jlimit(1, 16, p.midiChannel);
            emitCounted(off0,
                        juce::MidiMessage::noteOff(
                            c, p.midiNote, (juce::uint8)juce::jlimit(0, 127, p.offVelocity)));
        }
        rtPendingOffCount_ = 0;
        // Release this source's pedal before the chase restates the NEW position. A note-off
        // while CC64 is still down would leave the abandoned note hanging across the jump.
        // Forget the CC64 delivery slots so the chase is not deduped against the pre-release
        // value (the pedal-up we just sent is not what those slots remember).
        audioThread_releaseTransportOwnedSustain(host, off0);
        for (int si = 0; si < (int)snap->ccStreams.size() && si < kMaxRtCcStreams; ++si)
        {
            if ((int)snap->ccStreams[(size_t)si].controller == 64)
            {
                rtCcLastSentValue_[(size_t)si] = -1;
            }
        }
    }
    else
    {
        int w = 0;
        for (int i = 0; i < rtPendingOffCount_; ++i)
        {
            const PendingTransportNoteOff p = rtPendingOffs_[(size_t)i];
            const int c = juce::jlimit(1, 16, p.midiChannel);
            const auto offVel = (juce::uint8)juce::jlimit(0, 127, p.offVelocity);
            if (p.dueAbsSample >= segEnd)
            {
                rtPendingOffs_[(size_t)w++] = p;
                continue;
            }
            if (p.dueAbsSample >= timelineSegStart && p.dueAbsSample < segEnd)
            {
                const int rel = static_cast<int>(p.dueAbsSample - timelineSegStart);
                const int o = juce::jlimit(0, deviceBlockNumSamples - 1, rel + bufferOffsetInDevice);
                emitCounted(o, juce::MidiMessage::noteOff(c, p.midiNote, offVel));
                continue;
            }
            emitCounted(off0, juce::MidiMessage::noteOff(c, p.midiNote, offVel));
        }
        rtPendingOffCount_ = w;
    }

    rtLastSegEndTimeline_ = segEnd;

    // Track-state gate (snapshot) + host readiness of the host ACTUALLY delivered to this block
    // (Primary, or the Secondary while it is the transport source). Pending note-offs above are
    // always flushed so mute/off/host-swap never strands sounding notes. A live-MIDI take on this
    // source row suppresses its own clips the same way (earlier takes must not double the live
    // performance; other rows into the same instrument keep playing).
    const bool trackStateGate = soloForceAudibleOverridesMute ? snap->playbackEnabledIgnoringMute
                                                              : snap->playbackEnabled;
    if (!trackStateGate || !host.acceptsTransportMidi()
        || rtSuppressTransportClipsForRecording_.load(std::memory_order_acquire)
        || soloSuppressNewEvents)
    {
        return;
    }

    // Stage D ordering rule: CC events are inserted BEFORE the note scan below, and the host block
    // buffer preserves insertion order at equal offsets — so a controller value at a note's start
    // sample is active before that Note On's attack. Pending note-offs (cleanup) were emitted
    // above, giving the documented "Note Off / cleanup → CC → Note On" priority.
    audioThread_scheduleCcForSegment(host, *snap, timelineSegStart, segEnd, discontinuity,
                                     bufferOffsetInDevice, deviceBlockNumSamples,
                                     outMidiEventsEmitted);
    audioThread_schedulePitchBendForSegment(host, *snap, timelineSegStart, segEnd, discontinuity,
                                            bufferOffsetInDevice, deviceBlockNumSamples,
                                            outMidiEventsEmitted);

    const int gate = juce::jmax(1, snap->gateSamples);

    // One merged, pre-segmented note list for the whole track (layering already applied at bake
    // time): ascending `absSample`, so a segment that ENDS at sample X (its Note Off emitted while
    // its earlier Note On is processed, or from the pending list above) always precedes a segment
    // that STARTS at X — the same-pitch off-before-on order the layering rule relies on.
    auto it = std::lower_bound(snap->notes.begin(), snap->notes.end(), timelineSegStart,
                               [](const InstrumentNoteRenderEvent& e, const std::int64_t s) {
                                   return e.absSample < s;
                               });
    for (; it != snap->notes.end() && it->absSample < segEnd; ++it)
    {
        const InstrumentNoteRenderEvent& ev = *it;
        if (ev.absSample < timelineSegStart)
        {
            continue;
        }

        const int onRel = static_cast<int>(ev.absSample - timelineSegStart);
        const int onOffset = juce::jlimit(0, deviceBlockNumSamples - 1, onRel + bufferOffsetInDevice);
        const float vel = static_cast<float>(ev.velocity) / 127.0f;
        const int noteCh = juce::jlimit(1, 16, (int)ev.midiChannel);
        emitCounted(onOffset, juce::MidiMessage::noteOn(noteCh, (int)ev.midiNote, vel));

        // Scheduled note ends send a **true** Note Off carrying the note's stored release
        // velocity (MIDI correctness; instruments are free to ignore the value).
        const auto offVel = (juce::uint8)juce::jlimit(0, 127, (int)ev.offVelocity);
        const std::int64_t dueAbs = (ev.noteOffAbsSample > ev.absSample)
                                        ? ev.noteOffAbsSample
                                        : (ev.absSample + static_cast<std::int64_t>(gate));
        if (dueAbs >= timelineSegStart && dueAbs < segEnd)
        {
            const int offRel = static_cast<int>(dueAbs - timelineSegStart);
            const int o = juce::jlimit(0, deviceBlockNumSamples - 1, offRel + bufferOffsetInDevice);
            emitCounted(o, juce::MidiMessage::noteOff(noteCh, (int)ev.midiNote, offVel));
        }
        else if (dueAbs >= segEnd)
        {
            if (rtPendingOffCount_ < kMaxPendingTransportOffs)
            {
                rtPendingOffs_[(size_t)rtPendingOffCount_++]
                    = { dueAbs, (int)ev.midiNote, noteCh, (int)ev.offVelocity };
            }
            else
            {
                emitCounted(juce::jmax(0, deviceBlockNumSamples - 1),
                            juce::MidiMessage::noteOff(noteCh, (int)ev.midiNote, offVel));
            }
        }
    }
}

void InstrumentTrackController::audioThread_scheduleCcForSegment(
    ExperimentalInstrumentHost& host,
    const InstrumentTrackRenderSnapshot& snap,
    const std::int64_t timelineSegStart,
    const std::int64_t segEnd,
    const bool discontinuity,
    const int bufferOffsetInDevice,
    const int deviceBlockNumSamples,
    int* outMidiEventsEmitted) noexcept
{
    if (snap.ccStreams.empty())
    {
        return;
    }
    const int off0 = juce::jlimit(0, deviceBlockNumSamples - 1, bufferOffsetInDevice);

    for (int si = 0; si < (int)snap.ccStreams.size(); ++si)
    {
        const InstrumentCcRenderStream& s = snap.ccStreams[(size_t)si];
        const bool trackedSlot = si < kMaxRtCcStreams;
        const int lastSent = trackedSlot ? rtCcLastSentValue_[(size_t)si] : -1;

        const auto emitCc = [&](const int offset, const int value) noexcept {
            if (trackedSlot && rtCcLastSentValue_[(size_t)si] == value)
            {
                return; // unchanged: repeated blocks / chases never flood the plugin
            }
            if ((int)s.controller == 64)
            {
                const unsigned bit = 1u << (juce::jlimit(1, 16, (int)s.midiChannel) - 1);
                if (value > 0)
                {
                    rtTransportSustainMask_ = (std::uint16_t)(rtTransportSustainMask_ | bit);
                }
                else
                {
                    rtTransportSustainMask_ = (std::uint16_t)(rtTransportSustainMask_ & ~bit);
                }
            }
            host.audioThread_addMidiEventForCurrentBlock(
                offset,
                juce::MidiMessage::controllerEvent(juce::jlimit(1, 16, (int)s.midiChannel),
                                                   (int)s.controller, value));
            if (trackedSlot)
            {
                rtCcLastSentValue_[(size_t)si] = value;
            }
            if (outMidiEventsEmitted != nullptr)
            {
                ++(*outMidiEventsEmitted);
            }
        };

        // Chase (playback start, seek, loop wrap, offline start, or nothing delivered yet):
        // the latest event STRICTLY before the segment start is the curve's value here — the
        // evaluator emitted one event per integer step, so this equals the interpolated value
        // inside Linear segments and the held value after the final point. No event before the
        // stream's first point ⇒ nothing is sent (no invented default).
        if (discontinuity || lastSent < 0)
        {
            auto it = std::lower_bound(s.events.begin(), s.events.end(), timelineSegStart,
                                       [](const InstrumentCcRenderEvent& e, const std::int64_t v) {
                                           return e.absSample < v;
                                       });
            if (it != s.events.begin())
            {
                emitCc(off0, (int)(it - 1)->value);
            }
        }

        // Due events inside [segStart, segEnd), in ascending order (equal-offset CC precede the
        // note-ons the caller schedules afterwards).
        auto it = std::lower_bound(s.events.begin(), s.events.end(), timelineSegStart,
                                   [](const InstrumentCcRenderEvent& e, const std::int64_t v) {
                                       return e.absSample < v;
                                   });
        for (; it != s.events.end() && it->absSample < segEnd; ++it)
        {
            const int rel = static_cast<int>(it->absSample - timelineSegStart);
            const int o = juce::jlimit(0, deviceBlockNumSamples - 1, rel + bufferOffsetInDevice);
            emitCc(o, (int)it->value);
        }
    }
}

void InstrumentTrackController::audioThread_schedulePitchBendForSegment(
    ExperimentalInstrumentHost& host,
    const InstrumentTrackRenderSnapshot& snap,
    const std::int64_t timelineSegStart,
    const std::int64_t segEnd,
    const bool discontinuity,
    const int bufferOffsetInDevice,
    const int deviceBlockNumSamples,
    int* outMidiEventsEmitted) noexcept
{
    if (snap.pitchBendStreams.empty())
    {
        return;
    }
    const int off0 = juce::jlimit(0, deviceBlockNumSamples - 1, bufferOffsetInDevice);

    for (int si = 0; si < (int)snap.pitchBendStreams.size(); ++si)
    {
        const InstrumentPitchBendRenderStream& s = snap.pitchBendStreams[(size_t)si];
        const bool trackedSlot = si < kMaxRtPitchBendStreams;
        const int lastSent = trackedSlot ? rtPitchBendLastSentValue_[(size_t)si] : -1;

        const auto emitPb = [&](const int offset, const int value) noexcept {
            if (trackedSlot && rtPitchBendLastSentValue_[(size_t)si] == value)
            {
                return; // unchanged: chases never flood the plugin
            }
            host.audioThread_addMidiEventForCurrentBlock(
                offset,
                juce::MidiMessage::pitchWheel(juce::jlimit(1, 16, (int)s.midiChannel),
                                              juce::jlimit(0, kMidiPitchBendMax, value)));
            if (trackedSlot)
            {
                rtPitchBendLastSentValue_[(size_t)si] = value;
            }
            if (outMidiEventsEmitted != nullptr)
            {
                ++(*outMidiEventsEmitted);
            }
        };

        // Chase: the latest point strictly before the segment start is the held wheel position
        // here (hold semantics). Nothing before the first point ⇒ nothing is sent (no invented
        // centre reset).
        if (discontinuity || lastSent < 0)
        {
            auto it = std::lower_bound(s.events.begin(), s.events.end(), timelineSegStart,
                                       [](const InstrumentPitchBendRenderEvent& e, const std::int64_t v) {
                                           return e.absSample < v;
                                       });
            if (it != s.events.begin())
            {
                emitPb(off0, (it - 1)->value);
            }
        }

        auto it = std::lower_bound(s.events.begin(), s.events.end(), timelineSegStart,
                                   [](const InstrumentPitchBendRenderEvent& e, const std::int64_t v) {
                                       return e.absSample < v;
                                   });
        for (; it != s.events.end() && it->absSample < segEnd; ++it)
        {
            const int rel = static_cast<int>(it->absSample - timelineSegStart);
            const int o = juce::jlimit(0, deviceBlockNumSamples - 1, rel + bufferOffsetInDevice);
            emitPb(o, it->value);
        }
    }
}

bool InstrumentTrackController::serializedProjectUsesEnabledGrooveAgentRow(
    const std::vector<ProjectFileExperimentalInstrumentTrackV1>& tracks) noexcept
{
    return selectedFirstEnabledSupportedExperimentalInstrumentPayload(tracks) != nullptr;
}

TrackId InstrumentTrackController::peekExperimentalInstrumentBindLaneId(
    Session* sessionNullable,
    const std::vector<ProjectFileExperimentalInstrumentTrackV1>& payloads,
    const std::vector<ProjectFileTrackV1>& persistedTracks) noexcept
{
    const ProjectFileExperimentalInstrumentTrackV1* chosen = selectedFirstEnabledSupportedExperimentalInstrumentPayload(payloads);
    if (chosen == nullptr)
    {
        return kInvalidTrackId;
    }
    return resolveExperimentalInstrumentBindLaneId(sessionNullable, chosen->trackId, &persistedTracks);
}

#include "app/ArrangementEventMerge.h"

#include "domain/AudioClip.h"
#include "engine/PlaybackMixHelpers.h"
#include "ui/experimental/ExperimentalMidiCcAutomation.h"
#include "ui/experimental/ExperimentalMidiPattern.h"
#include "ui/experimental/ExperimentalMidiPitchBend.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <tuple>
#include <unordered_set>

namespace arrangement_merge
{
namespace
{
    [[nodiscard]] SelectionCheck refused(SelectionCheck c, const char* reason)
    {
        c.ok = false;
        c.reason = reason;
        return c;
    }

    [[nodiscard]] bool windowsOverlap(const std::int64_t aStart,
                                      const std::int64_t aEnd,
                                      const std::int64_t bStart,
                                      const std::int64_t bEnd) noexcept
    {
        // Half-open: touching at an edge is not an overlap.
        return aStart < bEnd && bStart < aEnd;
    }

    /// Samples ↔ ticks of the merged clip, anchored at `anchor`. Every conversion is checked by
    /// converting back with the bake's own function, so a position the tick grid cannot hold is
    /// reported instead of rounded.
    struct TickGrid
    {
        std::int64_t anchor = 0;
        double bpm = 120.0;
        int tpq = kDefaultExperimentalTicksPerQuarter;
        double sr = 48000.0;

        /// Note-on tick for absolute sample `x` (`absoluteSampleForTimelineNote` uses signed ticks).
        [[nodiscard]] std::optional<std::int64_t> noteTickAt(const std::int64_t x) const noexcept
        {
            const std::int64_t guess = relativeSamplesToTicks(x - anchor, bpm, tpq, sr);
            for (const std::int64_t t : { guess, guess - 1, guess + 1 })
            {
                if (anchor + ticksToSignedSamples(t, bpm, tpq, sr) == x)
                {
                    return t;
                }
            }
            return std::nullopt;
        }

        /// Duration in ticks whose baked length is exactly `lengthSamples` (the bake uses
        /// `max(1, ticksToRelativeSamples(max(1, d)))`).
        [[nodiscard]] std::optional<std::int64_t> durationTicksFor(const std::int64_t lengthSamples) const noexcept
        {
            const std::int64_t guess = relativeSamplesToTicks(lengthSamples, bpm, tpq, sr);
            for (const std::int64_t d : { guess, guess - 1, guess + 1 })
            {
                if (d < 1)
                {
                    continue;
                }
                const std::int64_t baked = juce::jmax<std::int64_t>(1, ticksToRelativeSamples(d, bpm, tpq, sr));
                if (baked == lengthSamples)
                {
                    return d;
                }
            }
            return std::nullopt;
        }

        /// Controller / pitch-bend tick for absolute sample `x` (non-negative ticks only; the
        /// bake uses `ticksToRelativeSamples`, which clamps below tick 0).
        [[nodiscard]] std::optional<std::int64_t> controllerTickAt(const std::int64_t x) const noexcept
        {
            if (x < anchor)
            {
                return std::nullopt;
            }
            const std::int64_t guess = relativeSamplesToTicks(x - anchor, bpm, tpq, sr);
            for (const std::int64_t t : { guess, guess - 1, guess + 1 })
            {
                if (t >= 0 && anchor + ticksToRelativeSamples(t, bpm, tpq, sr) == x)
                {
                    return t;
                }
            }
            return std::nullopt;
        }
    };

    [[nodiscard]] juce::String secondsText(const std::int64_t sample, const double sr)
    {
        return juce::String((double)sample / juce::jmax(1.0, sr), 3) + " s";
    }

    /// One value per sample (the last one at that sample) and no repeat of the previous value:
    /// what an instrument ends up receiving from a stream, independent of how clips split it.
    template <typename Event, typename ValueOf>
    [[nodiscard]] std::vector<std::pair<std::int64_t, int>> effectiveStream(const std::vector<Event>& events,
                                                                         ValueOf valueOf)
    {
        std::vector<std::pair<std::int64_t, int>> collapsed;
        for (const Event& e : events)
        {
            if (!collapsed.empty() && collapsed.back().first == e.absSample)
            {
                collapsed.back().second = valueOf(e);
            }
            else
            {
                collapsed.emplace_back(e.absSample, valueOf(e));
            }
        }
        std::vector<std::pair<std::int64_t, int>> out;
        for (const auto& e : collapsed)
        {
            if (out.empty() || out.back().second != e.second)
            {
                out.push_back(e);
            }
        }
        return out;
    }

    struct NoteKey
    {
        std::int64_t on = 0;
        std::int64_t off = 0;
        int note = 0;
        int channel = 0;
        int velocity = 0;
        int offVelocity = 0;
        friend bool operator<(const NoteKey& a, const NoteKey& b) noexcept
        {
            return std::tie(a.on, a.off, a.note, a.channel, a.velocity, a.offVelocity)
                   < std::tie(b.on, b.off, b.note, b.channel, b.velocity, b.offVelocity);
        }
        friend bool operator==(const NoteKey& a, const NoteKey& b) noexcept
        {
            return !(a < b) && !(b < a);
        }
    };

    [[nodiscard]] std::vector<NoteKey> noteKeys(const InstrumentTrackRenderSnapshot& s)
    {
        std::vector<NoteKey> keys;
        keys.reserve(s.notes.size());
        for (const auto& n : s.notes)
        {
            keys.push_back({ n.absSample, n.noteOffAbsSample, n.midiNote, n.midiChannel, n.velocity, n.offVelocity });
        }
        std::sort(keys.begin(), keys.end());
        return keys;
    }

    /// The candidate stack: the original one without the selected clips, the merged clip inserted.
    [[nodiscard]] std::vector<const InstrumentMidiClip*> stackWithMerged(
        const std::vector<const InstrumentMidiClip*>& clipsBottomToTop,
        const std::unordered_set<std::uint64_t>& selected,
        const InstrumentMidiClip& merged,
        const std::size_t insertIndex)
    {
        std::vector<const InstrumentMidiClip*> out;
        for (const InstrumentMidiClip* c : clipsBottomToTop)
        {
            if (c != nullptr && selected.count(c->id) == 0)
            {
                out.push_back(c);
            }
        }
        out.insert(out.begin() + (std::ptrdiff_t)juce::jmin(insertIndex, out.size()), &merged);
        return out;
    }

    /// Build the merged clip for one tick anchor. `selectedBake` is the production bake of the
    /// selected clips alone (they overlap no other clip, so this is their exact contribution).
    [[nodiscard]] MidiMergeResult buildForAnchor(const InstrumentMidiClip& earliest,
                                                 const InstrumentTrackRenderSnapshot& selectedBake,
                                                 const MergeTarget& target,
                                                 const TickGrid& grid)
    {
        MidiMergeResult r;
        InstrumentMidiClip merged = earliest;
        merged.id = 0;
        merged.startSamples = target.startSamples;
        merged.lengthSamples = target.endExclusiveSamples - target.startSamples;
        merged.timelineAnchorSamples = grid.anchor;
        merged.pattern.timelineNotes.clear();
        merged.pattern.ccPoints.clear();
        merged.pattern.pitchBendPoints.clear();
        merged.pattern.bpm = grid.bpm;
        merged.pattern.ticksPerQuarter = grid.tpq;

        const auto offGrid = [&](const char* what, const std::int64_t sample) {
            r.ok = false;
            r.reason = juce::String("A ") + what + " at " + secondsText(sample, grid.sr)
                       + " lies between the MIDI ticks of the merged event, so merging would move it. "
                         "Nothing was merged.";
            return r;
        };

        // Notes: one stored note per audible segment, in time order.
        for (const InstrumentNoteRenderEvent& seg : selectedBake.notes)
        {
            const std::optional<std::int64_t> startTick = grid.noteTickAt(seg.absSample);
            if (!startTick.has_value())
            {
                return offGrid("note start", seg.absSample);
            }
            const std::int64_t off = seg.noteOffAbsSample > seg.absSample ? seg.noteOffAbsSample : seg.absSample + 1;
            const std::optional<std::int64_t> dur = grid.durationTicksFor(off - seg.absSample);
            if (!dur.has_value())
            {
                return offGrid("note end", off);
            }
            TimelineMidiNote n;
            n.midiNote = seg.midiNote;
            n.velocity = seg.velocity;
            n.offVelocity = seg.offVelocity;
            n.channel = seg.midiChannel;
            n.startTick = *startTick;
            n.durationTicks = *dur;
            merged.pattern.timelineNotes.push_back(n);
        }

        // Controllers: the values the bake sends, as hold points (chase, ramps and releases
        // included), so the merged clip's own chase and release add nothing.
        for (const InstrumentCcRenderStream& stream : selectedBake.ccStreams)
        {
            const auto values = effectiveStream(stream.events, [](const InstrumentCcRenderEvent& e) { return (int)e.value; });
            for (const auto& [sample, value] : values)
            {
                const std::optional<std::int64_t> tick = grid.controllerTickAt(sample);
                if (!tick.has_value())
                {
                    return offGrid("controller change", sample);
                }
                MidiCcPoint p;
                p.startTick = *tick;
                p.controller = stream.controller;
                p.channel = stream.midiChannel;
                p.value = (std::uint8_t)value;
                p.interpolationToNext = MidiCcInterpolation::hold;
                merged.pattern.ccPoints.push_back(p);
            }
        }
        (void)midi_cc::normalizePoints(merged.pattern.ccPoints);

        for (const InstrumentPitchBendRenderStream& stream : selectedBake.pitchBendStreams)
        {
            const auto values
                = effectiveStream(stream.events, [](const InstrumentPitchBendRenderEvent& e) { return e.value; });
            for (const auto& [sample, value] : values)
            {
                const std::optional<std::int64_t> tick = grid.controllerTickAt(sample);
                if (!tick.has_value())
                {
                    return offGrid("pitch-bend change", sample);
                }
                MidiPitchBendPoint p;
                p.startTick = *tick;
                p.channel = stream.midiChannel;
                p.value = value;
                merged.pattern.pitchBendPoints.push_back(p);
            }
        }
        (void)midi_pb::normalizePoints(merged.pattern.pitchBendPoints);

        r.ok = true;
        r.merged = std::move(merged);
        return r;
    }
} // namespace

SelectionCheck checkSelectionShape(const std::vector<ArrangementEventId>& selection)
{
    SelectionCheck c;
    if (selection.size() < 2)
    {
        return refused(c, "select two or more events");
    }
    c.target.kind = selection.front().kind;
    c.target.trackId = selection.front().trackId;
    for (const ArrangementEventId& id : selection)
    {
        if (id.trackId != c.target.trackId || id.kind != c.target.kind)
        {
            return refused(c, "events on one track only");
        }
        c.target.eventIds.push_back(id.eventId);
    }
    c.ok = true;
    return c;
}

SelectionCheck checkAudioTarget(const Track& track, SelectionCheck shape)
{
    if (!shape.ok)
    {
        return shape;
    }
    const std::unordered_set<std::uint64_t> selected(shape.target.eventIds.begin(), shape.target.eventIds.end());
    std::int64_t start = std::numeric_limits<std::int64_t>::max();
    std::int64_t end = std::numeric_limits<std::int64_t>::min();
    std::size_t found = 0;
    for (const PlacedClip& p : track.getPlacedClips())
    {
        if (selected.count(p.getId()) > 0)
        {
            ++found;
            start = juce::jmin(start, p.getStartSample());
            end = juce::jmax(end, p.getStartSample() + p.getEffectiveLengthSamples());
        }
    }
    if (found != selected.size() || end <= start)
    {
        return refused(shape, "the selection changed");
    }
    for (const PlacedClip& p : track.getPlacedClips())
    {
        if (selected.count(p.getId()) == 0
            && windowsOverlap(p.getStartSample(), p.getStartSample() + p.getEffectiveLengthSamples(), start, end))
        {
            return refused(shape, "an unselected event lies in between");
        }
    }
    shape.target.startSamples = start;
    shape.target.endExclusiveSamples = end;
    return shape;
}

SelectionCheck checkMidiTarget(const std::vector<const InstrumentMidiClip*>& clipsBottomToTop, SelectionCheck shape)
{
    if (!shape.ok)
    {
        return shape;
    }
    const std::unordered_set<std::uint64_t> selected(shape.target.eventIds.begin(), shape.target.eventIds.end());
    std::int64_t start = std::numeric_limits<std::int64_t>::max();
    std::int64_t end = std::numeric_limits<std::int64_t>::min();
    std::size_t found = 0;
    for (const InstrumentMidiClip* c : clipsBottomToTop)
    {
        if (c != nullptr && selected.count(c->id) > 0)
        {
            ++found;
            if (c->lengthSamples <= 0)
            {
                return refused(shape, "an event has no length");
            }
            start = juce::jmin(start, c->startSamples);
            end = juce::jmax(end, c->startSamples + c->lengthSamples);
        }
    }
    if (found != selected.size() || end <= start)
    {
        return refused(shape, "the selection changed");
    }
    for (const InstrumentMidiClip* c : clipsBottomToTop)
    {
        if (c != nullptr && selected.count(c->id) == 0 && c->lengthSamples > 0
            && windowsOverlap(c->startSamples, c->startSamples + c->lengthSamples, start, end))
        {
            return refused(shape, "an unselected event lies in between");
        }
    }
    shape.target.startSamples = start;
    shape.target.endExclusiveSamples = end;
    return shape;
}

int mergedAudioChannelCount(const Track& track, const MergeTarget& target)
{
    const std::unordered_set<std::uint64_t> selected(target.eventIds.begin(), target.eventIds.end());
    for (const PlacedClip& p : track.getPlacedClips())
    {
        if (selected.count(p.getId()) > 0 && p.getMaterial() != nullptr && p.getAudioClip().getNumChannels() > 1)
        {
            return 2;
        }
    }
    return 1;
}

juce::AudioBuffer<float> renderMergedAudio(const AudioRenderInput& input, const std::atomic<bool>* cancel)
{
    const std::int64_t length = input.endExclusiveSamples - input.startSamples;
    if (length <= 0 || length > (std::int64_t)std::numeric_limits<int>::max())
    {
        return {};
    }
    juce::AudioBuffer<float> stereo(2, (int)length);
    stereo.clear();
    float* const outL = stereo.getWritePointer(0);
    float* const outR = stereo.getWritePointer(1);

    // The clip-level stage of `renderAudioTrackPostStripToStereoScratchWithChainAccess`, over the
    // merged interval only: covering event per run (front-most wins), copy its window, then event
    // gain × fades. Runs are capped so a cancel is noticed promptly; splitting a run does not
    // change the result (the envelope is evaluated per sample from the run's offset).
    constexpr std::int64_t kMaxRun = 1 << 16;
    std::int64_t t = input.startSamples;
    while (t < input.endExclusiveSamples)
    {
        if (cancel != nullptr && cancel->load(std::memory_order_relaxed))
        {
            return {};
        }
        const std::int64_t nextBoundary
            = playback_mix_helpers::minBoundaryStrictlyAfterInLane(input.lane, t, input.endExclusiveSamples);
        const int run = (int)juce::jmin(nextBoundary - t, kMaxRun, input.endExclusiveSamples - t);
        if (run <= 0)
        {
            break;
        }
        const int row = playback_mix_helpers::findCoveringRowIndexInLane(input.lane, t);
        if (row >= 0)
        {
            const PlacedClip& p = input.lane[(std::size_t)row];
            const std::int64_t rel = t - p.getStartSample();
            const int off = (int)(rel + p.getLeftTrimSamples());
            const int out = (int)(t - input.startSamples);
            playback_mix_helpers::copyClipRunToStereoScratch(p.getAudioClip(), off, run, outL + out, outR + out);
            playback_mix_helpers::applyEventAmplitudeToStereo(outL + out,
                                                             outR + out,
                                                             run,
                                                             rel,
                                                             p.getEffectiveLengthSamples(),
                                                             p.getEventGainDb(),
                                                             p.getFadeInSamples(),
                                                             p.getFadeOutSamples());
        }
        t += run;
    }
    if (input.numChannels == 1)
    {
        juce::AudioBuffer<float> mono(1, (int)length);
        mono.copyFrom(0, 0, stereo, 0, 0, (int)length);
        return mono;
    }
    return stereo;
}

MidiMergeResult buildMergedMidiClip(const std::vector<const InstrumentMidiClip*>& clipsBottomToTop,
                                    const MergeTarget& target,
                                    const double sampleRate,
                                    const int trackMidiOutputChannel)
{
    MidiMergeResult result;
    const double sr = (sampleRate > 0.0 && std::isfinite(sampleRate)) ? sampleRate : 48000.0;
    const std::unordered_set<std::uint64_t> selected(target.eventIds.begin(), target.eventIds.end());

    std::vector<const InstrumentMidiClip*> selectedStack;
    std::size_t topmostSelectedIndex = 0;
    std::size_t unselectedBelowTopmost = 0;
    std::size_t unselectedSoFar = 0;
    for (std::size_t i = 0; i < clipsBottomToTop.size(); ++i)
    {
        const InstrumentMidiClip* c = clipsBottomToTop[i];
        if (c == nullptr)
        {
            continue;
        }
        if (selected.count(c->id) > 0)
        {
            selectedStack.push_back(c);
            topmostSelectedIndex = i;
            unselectedBelowTopmost = unselectedSoFar;
        }
        else
        {
            ++unselectedSoFar;
        }
    }
    (void)topmostSelectedIndex;
    if (selectedStack.size() != selected.size() || selectedStack.size() < 2)
    {
        result.reason = "The selected MIDI events changed. Nothing was merged.";
        return result;
    }

    // One tempo: ticks of the merged clip must mean the same time for every source. (Clips follow
    // the project tempo, so this only refuses inconsistent data.) The sources' PPQ may differ: the
    // merged clip is rebuilt from the baked samples and gets its own PPQ below.
    const auto bpmOf = [](const InstrumentMidiClip& c) { return c.pattern.bpm > 0.0 ? c.pattern.bpm : 120.0; };
    const double bpm = bpmOf(*selectedStack.front());
    const int sourceTpq = experimentalEffectiveTicksPerQuarter(selectedStack.front()->pattern);
    bool uniformSourceTpq = true;
    const InstrumentMidiClip* earliest = selectedStack.front();
    for (const InstrumentMidiClip* c : selectedStack)
    {
        if (bpmOf(*c) != bpm)
        {
            result.reason = "The selected MIDI events use different tempo settings. Nothing was merged.";
            return result;
        }
        uniformSourceTpq = uniformSourceTpq && experimentalEffectiveTicksPerQuarter(c->pattern) == sourceTpq;
        if (c->startSamples < earliest->startSamples)
        {
            earliest = c;
        }
    }

    InstrumentTrackRenderSnapshot selectedBake;
    InstrumentTrackController::bakeLayeredClipEvents(selectedStack, sr, kTrackMidiOutputChannelAny, selectedBake);
    InstrumentTrackRenderSnapshot before;
    InstrumentTrackController::bakeLayeredClipEvents(clipsBottomToTop, sr, kTrackMidiOutputChannelAny, before);

    // The merged clip's tick 0: one of the sources' anchors (or the merged start).
    std::vector<std::int64_t> anchors;
    for (const InstrumentMidiClip* c : selectedStack)
    {
        anchors.push_back(c->timelineAnchorSamples);
    }
    anchors.push_back(target.startSamples);
    std::sort(anchors.begin(), anchors.end());
    anchors.erase(std::unique(anchors.begin(), anchors.end()), anchors.end());

    // Tick resolutions to try, coarsest first. A split keeps both halves on one anchor, but moving
    // one half shifts its anchor by any number of SAMPLES, so its notes can lie between the ticks
    // of every source grid (at 120 BPM / 48 kHz / 960 PPQ a tick is 25 samples). The merged clip
    // therefore may get a finer PPQ: multiples of 960 (so bar / beat / sixteenth / editor length
    // units stay whole ticks) up to the first one with at most one sample per tick, where every
    // sample position is reachable by some tick (`ticksToRelativeSamples` rounds; with steps of at
    // most one sample, no sample is skipped). The first grid on which the merged clip bakes to
    // exactly the same events as before wins, so an ordinary merge keeps the source PPQ.
    std::vector<int> resolutions;
    if (uniformSourceTpq)
    {
        resolutions.push_back(sourceTpq);
    }
    const double samplesPerQuarter = sr * 60.0 / bpm;
    const int maxMultiple = juce::jmax(1, (int)std::ceil(samplesPerQuarter / (double)kDefaultExperimentalTicksPerQuarter));
    for (int k = 1; k <= maxMultiple; ++k)
    {
        const int candidateTpq = k * kDefaultExperimentalTicksPerQuarter;
        if (std::find(resolutions.begin(), resolutions.end(), candidateTpq) == resolutions.end())
        {
            resolutions.push_back(candidateTpq);
        }
    }

    MidiMergeResult firstFailure;
    for (const int tpq : resolutions)
    {
        for (const std::int64_t anchor : anchors)
        {
            TickGrid grid;
            grid.anchor = anchor;
            grid.bpm = bpm;
            grid.tpq = tpq;
            grid.sr = sr;
            MidiMergeResult candidate = buildForAnchor(*earliest, selectedBake, target, grid);
            if (candidate.ok)
            {
                candidate.insertIndexAfterRemoval = unselectedBelowTopmost;
                InstrumentTrackRenderSnapshot after;
                InstrumentTrackController::bakeLayeredClipEvents(
                    stackWithMerged(clipsBottomToTop, selected, candidate.merged, candidate.insertIndexAfterRemoval),
                    sr,
                    kTrackMidiOutputChannelAny,
                    after);
                juce::String difference;
                bool same = bakedEventsEquivalent(before, after, difference);
                if (same && trackMidiOutputChannel != kTrackMidiOutputChannelAny)
                {
                    // A fixed output channel folds native channels together, which can reorder
                    // same-sample controller changes; compare what the instrument really receives.
                    InstrumentTrackRenderSnapshot beforeForced;
                    InstrumentTrackRenderSnapshot afterForced;
                    InstrumentTrackController::bakeLayeredClipEvents(clipsBottomToTop, sr, trackMidiOutputChannel, beforeForced);
                    InstrumentTrackController::bakeLayeredClipEvents(
                        stackWithMerged(clipsBottomToTop, selected, candidate.merged, candidate.insertIndexAfterRemoval),
                        sr,
                        trackMidiOutputChannel,
                        afterForced);
                    same = bakedEventsEquivalent(beforeForced, afterForced, difference);
                }
                if (same)
                {
                    return candidate;
                }
                candidate.ok = false;
                candidate.reason = "The merged event would not play exactly like the selected events (" + difference
                                   + "). Nothing was merged.";
            }
            // Keep the most telling reason: a playback difference outranks "between ticks", which
            // a finer grid may still resolve.
            if (firstFailure.reason.isEmpty() || candidate.reason.startsWith("The merged event would not play"))
            {
                firstFailure = std::move(candidate);
            }
        }
    }
    firstFailure.ok = false;
    return firstFailure;
}

bool bakedEventsEquivalent(const InstrumentTrackRenderSnapshot& a,
                           const InstrumentTrackRenderSnapshot& b,
                           juce::String& firstDifference)
{
    if (noteKeys(a) != noteKeys(b))
    {
        firstDifference = "notes differ";
        return false;
    }
    const auto ccMap = [](const InstrumentTrackRenderSnapshot& s) {
        std::vector<std::tuple<int, int, std::vector<std::pair<std::int64_t, int>>>> m;
        for (const auto& stream : s.ccStreams)
        {
            auto values = effectiveStream(stream.events, [](const InstrumentCcRenderEvent& e) { return (int)e.value; });
            if (!values.empty())
            {
                m.emplace_back((int)stream.controller, (int)stream.midiChannel, std::move(values));
            }
        }
        std::sort(m.begin(), m.end());
        return m;
    };
    if (ccMap(a) != ccMap(b))
    {
        firstDifference = "controller changes differ";
        return false;
    }
    const auto pbMap = [](const InstrumentTrackRenderSnapshot& s) {
        std::vector<std::pair<int, std::vector<std::pair<std::int64_t, int>>>> m;
        for (const auto& stream : s.pitchBendStreams)
        {
            auto values = effectiveStream(stream.events, [](const InstrumentPitchBendRenderEvent& e) { return e.value; });
            if (!values.empty())
            {
                m.emplace_back((int)stream.midiChannel, std::move(values));
            }
        }
        std::sort(m.begin(), m.end());
        return m;
    };
    if (pbMap(a) != pbMap(b))
    {
        firstDifference = "pitch bend differs";
        return false;
    }
    return true;
}
} // namespace arrangement_merge

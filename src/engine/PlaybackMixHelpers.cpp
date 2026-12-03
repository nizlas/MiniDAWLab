#include "engine/PlaybackMixHelpers.h"

#include "domain/AudioClip.h"
#include "domain/EventAmplitude.h"
#include "domain/PlacedClip.h"
#include "domain/SessionSnapshot.h"
#include "domain/Track.h"
#include "domain/TrackStereoPan.h"
#include "engine/PlaybackEngine.h"
#include "plugins/ExperimentalInstrumentHost.h"
#include "plugins/PluginInsertHost.h"

#include <juce_audio_basics/juce_audio_basics.h>

#include <cmath>
#include <limits>

namespace playback_mix_helpers
{

const Track* findCanonicalMasterTrack(const SessionSnapshot& snap) noexcept
{
    const int idx = snap.findCanonicalMasterTrackIndex();
    if (idx < 0)
    {
        return nullptr;
    }
    return &snap.getTrack(idx);
}

int findCoveringRowIndexInLane(const std::vector<PlacedClip>& lane, const std::int64_t t) noexcept
{
    for (int i = 0; i < (int)lane.size(); ++i)
    {
        const PlacedClip& p = lane[(size_t)i];
        const std::int64_t s = p.getStartSample();
        const std::int64_t e = s + p.getEffectiveLengthSamples();
        if (t >= s && t < e)
        {
            return i;
        }
    }
    return -1;
}

std::int64_t minBoundaryStrictlyAfterInLane(const std::vector<PlacedClip>& lane,
                                            const std::int64_t t,
                                            const std::int64_t timelineEnd) noexcept
{
    std::int64_t m = std::numeric_limits<std::int64_t>::max();
    for (int i = 0; i < (int)lane.size(); ++i)
    {
        const PlacedClip& p = lane[(size_t)i];
        const std::int64_t s = p.getStartSample();
        const std::int64_t e = s + p.getEffectiveLengthSamples();
        if (s > t)
        {
            m = juce::jmin(m, s);
        }
        if (e > t)
        {
            m = juce::jmin(m, e);
        }
    }
    if (timelineEnd > t)
    {
        m = juce::jmin(m, timelineEnd);
    }
    if (m == std::numeric_limits<std::int64_t>::max())
    {
        m = timelineEnd;
    }
    return m;
}

void addClipRunToOutputs(const AudioClip& clip,
                         const int offInMaterial,
                         const int run,
                         const int outFrame0,
                         const int numOutChannels,
                         float* const* outputChannelData,
                         const float trackGain,
                         const float stereoPan) noexcept
{
    const int numSourceChannels = clip.getNumChannels();
    const juce::AudioBuffer<float>& buf = clip.getAudio();
    const float gL = trackPanLawGainLeft(stereoPan);
    const float gR = trackPanLawGainRight(stereoPan);

    if (numOutChannels == 1 && numSourceChannels == 1)
    {
        float* d = outputChannelData[0];
        if (d != nullptr)
        {
            const float fold = 0.5f * (gL + gR) * trackGain;
            juce::FloatVectorOperations::addWithMultiply(
                d + outFrame0, buf.getReadPointer(0) + offInMaterial, fold, run);
        }
        return;
    }

    for (int outChannel = 0; outChannel < numOutChannels; ++outChannel)
    {
        float* d = outputChannelData[outChannel];
        if (d == nullptr)
        {
            continue;
        }
        float* const dest = d + outFrame0;
        const bool duplicateMono = (numSourceChannels == 1 && numOutChannels >= 2
                                    && (outChannel == 0 || outChannel == 1));
        if (duplicateMono)
        {
            const float g = (outChannel == 0) ? gL : gR;
            juce::FloatVectorOperations::addWithMultiply(
                dest, buf.getReadPointer(0) + offInMaterial, trackGain * g, run);
        }
        else if (outChannel < numSourceChannels)
        {
            const float bal = (outChannel == 0) ? gL : gR;
            juce::FloatVectorOperations::addWithMultiply(
                dest, buf.getReadPointer(outChannel) + offInMaterial, trackGain * bal, run);
        }
    }
}

void copyClipRunToStereoScratch(const AudioClip& clip,
                                const int offInMaterial,
                                const int run,
                                float* scratchL,
                                float* scratchR) noexcept
{
    const int numSourceChannels = clip.getNumChannels();
    const juce::AudioBuffer<float>& buf = clip.getAudio();
    const float* src0 = buf.getReadPointer(0) + offInMaterial;
    if (numSourceChannels == 1)
    {
        juce::FloatVectorOperations::copy(scratchL, src0, run);
        juce::FloatVectorOperations::copy(scratchR, src0, run);
    }
    else
    {
        juce::FloatVectorOperations::copy(scratchL, src0, run);
        if (numSourceChannels >= 2)
        {
            juce::FloatVectorOperations::copy(scratchR, buf.getReadPointer(1) + offInMaterial, run);
        }
        else
        {
            juce::FloatVectorOperations::clear(scratchR, run);
        }
    }
}

void multiplyStereoScratchLR(float* const* scratchPtrs, const int run, const float gainL, const float gainR) noexcept
{
    if (scratchPtrs == nullptr || run <= 0)
    {
        return;
    }
    if (float* L = scratchPtrs[0])
    {
        juce::FloatVectorOperations::multiply(L, gainL, run);
    }
    if (float* R = scratchPtrs[1])
    {
        juce::FloatVectorOperations::multiply(R, gainR, run);
    }
}

void addStereoScratchToDeviceOutputs(float* const* scratchPtrs,
                                     const int run,
                                     const int outFrame0,
                                     const int numOutputChannels,
                                     float* const* outputChannelData,
                                     const float trackGain) noexcept
{
    if (scratchPtrs == nullptr || run <= 0)
    {
        return;
    }
    const float* L = scratchPtrs[0];
    const float* R = scratchPtrs[1];
    if (L == nullptr || R == nullptr)
    {
        return;
    }
    if (numOutputChannels <= 0)
    {
        return;
    }
    if (numOutputChannels == 1)
    {
        float* d = outputChannelData[0];
        if (d != nullptr)
        {
            float* const dest = d + outFrame0;
            const float halfGain = 0.5f * trackGain;
            juce::FloatVectorOperations::addWithMultiply(dest, L, halfGain, run);
            juce::FloatVectorOperations::addWithMultiply(dest, R, halfGain, run);
        }
    }
    else
    {
        if (float* d0 = outputChannelData[0])
        {
            juce::FloatVectorOperations::addWithMultiply(d0 + outFrame0, L, trackGain, run);
        }
        if (numOutputChannels >= 2)
        {
            if (float* d1 = outputChannelData[1])
            {
                juce::FloatVectorOperations::addWithMultiply(d1 + outFrame0, R, trackGain, run);
            }
        }
    }
}

void scaleStereoScratch(float* const* scratchPtrs, const int run, const float gain) noexcept
{
    if (scratchPtrs == nullptr || run <= 0)
    {
        return;
    }
    if (float* L = scratchPtrs[0])
    {
        juce::FloatVectorOperations::multiply(L, gain, run);
    }
    if (float* R = scratchPtrs[1])
    {
        juce::FloatVectorOperations::multiply(R, gain, run);
    }
}

void mixExperimentalInstrumentAfterTracks(ExperimentalInstrumentHost* host,
                                          float* const* outputChannelData,
                                          const int numOutputChannels,
                                          const int numSamples,
                                          const float instrumentGain,
                                          const float stereoPan) noexcept
{
    if (host == nullptr || numSamples <= 0)
    {
        return;
    }
    host->audioThread_processBlockAndAddToOutputs(
        outputChannelData, numOutputChannels, numSamples, instrumentGain, stereoPan);
}

const ExperimentalInstrumentPlaybackEntry* findExperimentalInstrumentPlaybackEntry(
    const ExperimentalInstrumentPlaybackSnapshot& snap,
    const TrackId trackId) noexcept
{
    for (const auto& e : snap.entries)
    {
        if (e.trackId != trackId)
        {
            continue;
        }
        if (e.host == nullptr || e.midiController == nullptr)
        {
            continue;
        }
        return &e;
    }
    return nullptr;
}

namespace
{
    // -----------------------------------------------------------------------
    // Pre-gain (dB on Track → linear here). Applied BEFORE Pre inserts on audio lanes;
    // see PreGainRampState in the header for the ramp/priming contract.
    // -----------------------------------------------------------------------

    [[nodiscard]] float trackPreGainLinear(const Track& tr) noexcept
    {
        const float db = tr.getPreGainDb();
        // Exact-default fast path: unity multiplies are skipped entirely at the call sites,
        // so a 0.0 dB track renders through the identical code path as before this feature.
        return db == 0.0f ? 1.0f : juce::Decibels::decibelsToGain(db);
    }

    /// Loads the last-applied linear pre-gain for `trackIndex` (target when unprimed/absent)
    /// and stores the new target. Returns the value the current block should ramp FROM.
    [[nodiscard]] float exchangePreGainRampStart(
        playback_mix_helpers::PreGainRampState* const ramp,
        const int trackIndex,
        const float targetLinear) noexcept
    {
        if (ramp == nullptr || trackIndex < 0
            || trackIndex >= playback_mix_helpers::PreGainRampState::kMaxTracks)
        {
            return targetLinear;
        }
        const float prev = ramp->lastAppliedLinear[(size_t)trackIndex];
        ramp->lastAppliedLinear[(size_t)trackIndex] = targetLinear;
        return prev >= 0.0f ? prev : targetLinear;
    }

    /// Per-sample linear gain ramp g0 → g1 on both scratch channels (only while a live
    /// pre-gain adjustment is settling; steady state uses the vectorized constant path).
    void scaleStereoScratchRamped(float* const* scratchPtrs,
                                  const int run,
                                  const float g0,
                                  const float g1) noexcept
    {
        if (scratchPtrs == nullptr || run <= 0)
        {
            return;
        }
        const float step = (g1 - g0) / (float)run;
        for (int ch = 0; ch < 2; ++ch)
        {
            float* const d = scratchPtrs[ch];
            if (d == nullptr)
            {
                continue;
            }
            float g = g0;
            for (int i = 0; i < run; ++i)
            {
                d[i] *= g;
                g += step;
            }
        }
    }

    /// Dry-path (no active inserts) variant of `addClipRunToOutputs` with a per-sample
    /// pre-gain ramp `pre0 → pre1` folded on top of the constant fader × pan gains.
    void addClipRunToOutputsPreGainRamped(const AudioClip& clip,
                                          const int offInMaterial,
                                          const int run,
                                          const int outFrame0,
                                          const int numOutChannels,
                                          float* const* outputChannelData,
                                          const float trackGain,
                                          const float stereoPan,
                                          const float pre0,
                                          const float pre1) noexcept
    {
        if (run <= 0)
        {
            return;
        }
        const int numSourceChannels = clip.getNumChannels();
        const juce::AudioBuffer<float>& buf = clip.getAudio();
        const float gL = trackPanLawGainLeft(stereoPan);
        const float gR = trackPanLawGainRight(stereoPan);
        const float preStep = (pre1 - pre0) / (float)run;

        auto addRamped = [run, pre0, preStep](float* dest, const float* src,
                                              const float constGain) noexcept {
            float pre = pre0;
            for (int i = 0; i < run; ++i)
            {
                dest[i] += src[i] * pre * constGain;
                pre += preStep;
            }
        };

        if (numOutChannels == 1 && numSourceChannels == 1)
        {
            if (float* d = outputChannelData[0])
            {
                addRamped(d + outFrame0, buf.getReadPointer(0) + offInMaterial,
                          0.5f * (gL + gR) * trackGain);
            }
            return;
        }
        for (int outChannel = 0; outChannel < numOutChannels; ++outChannel)
        {
            float* d = outputChannelData[outChannel];
            if (d == nullptr)
            {
                continue;
            }
            float* const dest = d + outFrame0;
            const bool duplicateMono = (numSourceChannels == 1 && numOutChannels >= 2
                                        && (outChannel == 0 || outChannel == 1));
            if (duplicateMono)
            {
                addRamped(dest, buf.getReadPointer(0) + offInMaterial,
                          trackGain * ((outChannel == 0) ? gL : gR));
            }
            else if (outChannel < numSourceChannels)
            {
                addRamped(dest, buf.getReadPointer(outChannel) + offInMaterial,
                          trackGain * ((outChannel == 0) ? gL : gR));
            }
        }
    }

} // namespace

    /// Event gain × linear fade on both scratch channels. Unity (0 dB, no fades) returns
    /// without touching the buffer. A constant run is one vector multiply; a fade is per sample.
    /// No allocation. Same factor on L and R. Declared in the header so Merge events renders the
    /// event amplitude with exactly this arithmetic.
    void applyEventAmplitudeToStereo(float* scratchL,
                                     float* scratchR,
                                     const int run,
                                     const std::int64_t rel0,
                                     const std::int64_t eventLength,
                                     const float gainDb,
                                     const std::int64_t fadeInSamples,
                                     const std::int64_t fadeOutSamples) noexcept
    {
        if (run <= 0 || scratchL == nullptr || scratchR == nullptr)
        {
            return;
        }
        if (gainDb == 0.0f && fadeInSamples <= 0 && fadeOutSamples <= 0)
        {
            return;
        }
        const float g = event_amplitude::linearGain(gainDb);
        if (event_amplitude::isConstantOverRun(rel0, run, eventLength, fadeInSamples, fadeOutSamples))
        {
            if (g != 1.0f)
            {
                juce::FloatVectorOperations::multiply(scratchL, g, run);
                juce::FloatVectorOperations::multiply(scratchR, g, run);
            }
            return;
        }
        for (int i = 0; i < run; ++i)
        {
            const float a = g * event_amplitude::envelopeAt(
                                    rel0 + static_cast<std::int64_t>(i), eventLength, fadeInSamples, fadeOutSamples);
            scratchL[i] *= a;
            scratchR[i] *= a;
        }
    }

namespace
{

    /// Dry path when the run crosses a fade (and, if asked, a pre-gain ramp). Event gain,
    /// the fade, pre-gain, fader and pan are each applied once. The pre-gain step matches
    /// `addClipRunToOutputsPreGainRamped`.
    void addClipRunToOutputsWithEventEnvelope(const AudioClip& clip,
                                              const int offInMaterial,
                                              const int run,
                                              const int outFrame0,
                                              const int numOutChannels,
                                              float* const* outputChannelData,
                                              const float trackGain,
                                              const float stereoPan,
                                              const float pre0,
                                              const float pre1,
                                              const std::int64_t rel0,
                                              const std::int64_t eventLength,
                                              const float eventGainDb,
                                              const std::int64_t fadeInSamples,
                                              const std::int64_t fadeOutSamples) noexcept
    {
        if (run <= 0 || outputChannelData == nullptr)
        {
            return;
        }
        const int numSourceChannels = clip.getNumChannels();
        const juce::AudioBuffer<float>& buf = clip.getAudio();
        const float gL = trackPanLawGainLeft(stereoPan);
        const float gR = trackPanLawGainRight(stereoPan);
        const float eg = event_amplitude::linearGain(eventGainDb);
        const float preStep = (pre1 - pre0) / static_cast<float>(run);

        auto addEnv = [&](float* dest, const float* src, const float constGain) noexcept {
            float pre = pre0;
            for (int i = 0; i < run; ++i)
            {
                const float env = event_amplitude::envelopeAt(
                    rel0 + static_cast<std::int64_t>(i), eventLength, fadeInSamples, fadeOutSamples);
                dest[i] += src[i] * pre * constGain * eg * env;
                pre += preStep;
            }
        };

        if (numOutChannels == 1 && numSourceChannels == 1)
        {
            if (float* d = outputChannelData[0])
            {
                addEnv(d + outFrame0, buf.getReadPointer(0) + offInMaterial,
                       0.5f * (gL + gR) * trackGain);
            }
            return;
        }
        for (int outChannel = 0; outChannel < numOutChannels; ++outChannel)
        {
            float* d = outputChannelData[outChannel];
            if (d == nullptr)
            {
                continue;
            }
            float* const dest = d + outFrame0;
            const bool duplicateMono = (numSourceChannels == 1 && numOutChannels >= 2
                                        && (outChannel == 0 || outChannel == 1));
            if (duplicateMono)
            {
                addEnv(dest, buf.getReadPointer(0) + offInMaterial,
                       trackGain * ((outChannel == 0) ? gL : gR));
            }
            else if (outChannel < numSourceChannels)
            {
                addEnv(dest, buf.getReadPointer(outChannel) + offInMaterial,
                       trackGain * ((outChannel == 0) ? gL : gR));
            }
        }
    }
} // namespace

void renderAudioTracksClipSummingForSegment(const SessionSnapshot& sessionSnap,
                                            const std::int64_t timelineStartAudible,
                                            const int audibleRun,
                                            const int destOutFrame0,
                                            const int numOutputChannels,
                                            float* const* outputChannelData,
                                            PluginInsertHost* pluginHost,
                                            const TrackId omitClipPlaybackForTrack,
                                            const std::int64_t timelineEnd,
                                            const int onlyTrackIndex,
                                            PreGainRampState* const preGainRamp,
                                            const LiveInputMonitorSnapshot* const monitored,
                                            const SoloMuteView* const soloView,
                                            const bool feedSilenceOnly) noexcept
{
    if (audibleRun <= 0)
    {
        return;
    }

    for (int ti = 0; ti < sessionSnap.getNumTracks(); ++ti)
    {
        if (onlyTrackIndex >= 0 && ti != onlyTrackIndex)
        {
            continue;
        }
        const Track& tr = sessionSnap.getTrack(ti);
        if (tr.getKind() == TrackKind::Instrument || tr.getKind() == TrackKind::Group
            || tr.getKind() == TrackKind::Master)
        {
            continue;
        }
        if (omitClipPlaybackForTrack != kInvalidTrackId && tr.getId() == omitClipPlaybackForTrack)
        {
            continue;
        }
        // Monitor ON suppresses this track's clip playback AND its insert processing here — the
        // dedicated live-input monitoring pass runs the same insert chain on the live input
        // exactly once per callback instead (never both: no double processing, no clip+input mix).
        if (monitored != nullptr && monitored->contains(tr.getId()))
        {
            continue;
        }
        if (tr.isTrackOff())
        {
            continue;
        }
        // Solo-aware effective mute (`SoloMuteView`): stored flags untouched; a muted-like track
        // keeps processing with gain 0 (same 1.1.9 discipline as plain Mute).
        const bool effectiveMuted = solo_mute_view::effectiveTrackMuted(soloView, tr);
        const float storedFaderGain = tr.getChannelFaderGain();
        const float effectiveGain = effectiveMuted ? 0.0f : storedFaderGain;
        if (!effectiveMuted && storedFaderGain <= 0.0f)
        {
            continue;
        }
        // Pre-gain: BEFORE Pre inserts (equal on all channels; stereo balance untouched).
        // Ramped across this segment when a live adjustment changed the target (see header).
        const float preGainTarget = trackPreGainLinear(tr);
        const float preGainStart = exchangePreGainRampStart(preGainRamp, ti, preGainTarget);
        const bool preGainRamping = std::fabs(preGainStart - preGainTarget) > 1.0e-6f;
        const std::vector<PlacedClip>& lane = tr.getPlacedClips();
        const bool useInsert = pluginHost != nullptr
                               && pluginHost->audioThread_hasActivePluginForTrack(tr.getId());
        if (feedSilenceOnly)
        {
            // Stop/pause: the playhead is not feeding clips. Zeros keep an active tail moving
            // through the same chain. Event gain and fades are not applied.
            if (useInsert && effectiveGain > 0.0f)
            {
                pluginHost->audioThread_clearScratch(PluginInsertHost::kInsertChannels, audibleRun);
                if (float* const* scratch = pluginHost->audioThread_getScratchWritePointers())
                {
                    pluginHost->audioThread_processChainForTrack(tr.getId(), InsertStage::Pre, audibleRun);
                    scaleStereoScratch(scratch, audibleRun, effectiveGain);
                    pluginHost->audioThread_processChainForTrack(tr.getId(), InsertStage::Post, audibleRun);
                    multiplyStereoScratchLR(scratch,
                                            audibleRun,
                                            trackPanLawGainLeft(tr.getStereoPan()),
                                            trackPanLawGainRight(tr.getStereoPan()));
                    addStereoScratchToDeviceOutputs(scratch,
                                                    audibleRun,
                                                    destOutFrame0,
                                                    numOutputChannels,
                                                    outputChannelData,
                                                    1.0f);
                }
            }
            continue;
        }
        std::int64_t t = timelineStartAudible;
        int out0 = 0;
        while (out0 < audibleRun)
        {
            const int row = findCoveringRowIndexInLane(lane, t);
            const std::int64_t nextB = minBoundaryStrictlyAfterInLane(lane, t, timelineEnd);
            jassert(nextB > t);
            int run = static_cast<int>(juce::jmin(
                static_cast<std::int64_t>(audibleRun - out0), nextB - t));
            jassert(run > 0);

            if (row >= 0)
            {
                const PlacedClip& p = lane[(size_t)row];
                const AudioClip& c = p.getAudioClip();
                const std::int64_t rel = t - p.getStartSample();
                jassert(rel >= 0);
                jassert(rel + static_cast<std::int64_t>(run) <= p.getEffectiveLengthSamples());
                const int off = static_cast<int>(rel + p.getLeftTrimSamples());
                jassert(off >= 0);
                jassert(off + run <= c.getNumSamples());
                const int destFrame = destOutFrame0 + out0;

                // Segment-local pre-gain ramp endpoints (constant == target when not ramping).
                const float pre0 = preGainRamping
                                       ? preGainStart + (preGainTarget - preGainStart)
                                                            * ((float)out0 / (float)audibleRun)
                                       : preGainTarget;
                const float pre1 = preGainRamping
                                       ? preGainStart + (preGainTarget - preGainStart)
                                                            * ((float)(out0 + run) / (float)audibleRun)
                                       : preGainTarget;

                // Event gain × fade, once, before pre-gain. Unity keeps the previous call.
                const float eventLin = p.getEventGainLinear();
                const bool eventVaries = !event_amplitude::isConstantOverRun(
                    rel, run, p.getEffectiveLengthSamples(), p.getFadeInSamples(), p.getFadeOutSamples());
                const float dryFader = (eventLin == 1.0f) ? effectiveGain : effectiveGain * eventLin;

                if (useInsert && effectiveGain > 0.0f)
                {
                    pluginHost->audioThread_clearScratch(PluginInsertHost::kInsertChannels, run);
                    if (float* const* scratch = pluginHost->audioThread_getScratchWritePointers())
                    {
                        copyClipRunToStereoScratch(c, off, run, scratch[0], scratch[1]);
                        applyEventAmplitudeToStereo(scratch[0],
                                                    scratch[1],
                                                    run,
                                                    rel,
                                                    p.getEffectiveLengthSamples(),
                                                    p.getEventGainDb(),
                                                    p.getFadeInSamples(),
                                                    p.getFadeOutSamples());
                        if (preGainRamping)
                        {
                            scaleStereoScratchRamped(scratch, run, pre0, pre1);
                        }
                        else if (preGainTarget != 1.0f)
                        {
                            scaleStereoScratch(scratch, run, preGainTarget);
                        }
                        pluginHost->audioThread_processChainForTrack(tr.getId(), InsertStage::Pre, run);
                        scaleStereoScratch(scratch, run, effectiveGain);
                        pluginHost->audioThread_processChainForTrack(tr.getId(), InsertStage::Post, run);
                        multiplyStereoScratchLR(scratch,
                                                run,
                                                trackPanLawGainLeft(tr.getStereoPan()),
                                                trackPanLawGainRight(tr.getStereoPan()));
                        addStereoScratchToDeviceOutputs(scratch,
                                                        run,
                                                        destFrame,
                                                        numOutputChannels,
                                                        outputChannelData,
                                                        1.0f);
                    }
                }
                else if (eventVaries)
                {
                    addClipRunToOutputsWithEventEnvelope(c, off, run, destFrame, numOutputChannels,
                                                         outputChannelData, effectiveGain,
                                                         tr.getStereoPan(), pre0, pre1, rel,
                                                         p.getEffectiveLengthSamples(),
                                                         p.getEventGainDb(), p.getFadeInSamples(),
                                                         p.getFadeOutSamples());
                }
                else if (preGainRamping)
                {
                    addClipRunToOutputsPreGainRamped(c, off, run, destFrame, numOutputChannels,
                                                     outputChannelData, dryFader,
                                                     tr.getStereoPan(), pre0, pre1);
                }
                else
                {
                    // Dry path: constant event gain folds with pre-gain and the fader (still once).
                    addClipRunToOutputs(c, off, run, destFrame, numOutputChannels,
                                        outputChannelData, dryFader * preGainTarget,
                                        tr.getStereoPan());
                }
            }
            else if (useInsert && effectiveGain > 0.0f)
            {
                // The event extent chooses when source audio is fed, not when the chain may
                // sound. Zeros keep an active tail moving, and that output still reaches the
                // bus. Event gain and fades stay on the source copy above; they do not scale
                // this tail. Off already returned. Mute and a fader at −∞ still skip.
                pluginHost->audioThread_clearScratch(PluginInsertHost::kInsertChannels, run);
                if (float* const* scratch = pluginHost->audioThread_getScratchWritePointers())
                {
                    const int destFrame = destOutFrame0 + out0;
                    pluginHost->audioThread_processChainForTrack(tr.getId(), InsertStage::Pre, run);
                    scaleStereoScratch(scratch, run, effectiveGain);
                    pluginHost->audioThread_processChainForTrack(tr.getId(), InsertStage::Post, run);
                    multiplyStereoScratchLR(scratch,
                                            run,
                                            trackPanLawGainLeft(tr.getStereoPan()),
                                            trackPanLawGainRight(tr.getStereoPan()));
                    addStereoScratchToDeviceOutputs(scratch,
                                                    run,
                                                    destFrame,
                                                    numOutputChannels,
                                                    outputChannelData,
                                                    1.0f);
                }
            }
            t += run;
            out0 += run;
        }
        jassert(out0 == audibleRun);
        jassert(t - timelineStartAudible == static_cast<std::int64_t>(audibleRun));
    }
}

void processBusChannelStripToOutputs(const Track& busTrack,
                                     float* const* busScratchStereo,
                                     const int destOutFrame0,
                                     const int numSamples,
                                     const int numOutputChannels,
                                     float* const* outputChannelData,
                                     PluginInsertHost* pluginHost,
                                     const SoloMuteView* const soloView) noexcept
{
    if (numSamples <= 0 || busScratchStereo == nullptr || outputChannelData == nullptr)
    {
        return;
    }
    if (busTrack.isTrackOff())
    {
        return;
    }

    const bool effectiveMuted = solo_mute_view::effectiveTrackMuted(soloView, busTrack);
    const float storedFaderGain = busTrack.getChannelFaderGain();
    const float effectiveGain = effectiveMuted ? 0.0f : storedFaderGain;
    if (!effectiveMuted && storedFaderGain <= 0.0f)
    {
        return;
    }

    const bool useInsert = pluginHost != nullptr
                           && pluginHost->audioThread_hasActivePluginForTrack(busTrack.getId());

    if (useInsert && effectiveGain > 0.0f)
    {
        pluginHost->audioThread_clearScratch(PluginInsertHost::kInsertChannels, numSamples);
        if (float* const* scratch = pluginHost->audioThread_getScratchWritePointers())
        {
            if (scratch[0] != nullptr && scratch[1] != nullptr && busScratchStereo[0] != nullptr
                && busScratchStereo[1] != nullptr)
            {
                juce::FloatVectorOperations::copy(scratch[0] + destOutFrame0,
                                                  busScratchStereo[0] + destOutFrame0,
                                                  numSamples);
                juce::FloatVectorOperations::copy(scratch[1] + destOutFrame0,
                                                  busScratchStereo[1] + destOutFrame0,
                                                  numSamples);
            }
            pluginHost->audioThread_processChainForTrack(busTrack.getId(), InsertStage::Pre, numSamples);
            scaleStereoScratch(scratch, numSamples, effectiveGain);
            pluginHost->audioThread_processChainForTrack(busTrack.getId(), InsertStage::Post, numSamples);
            multiplyStereoScratchLR(scratch,
                                    numSamples,
                                    trackPanLawGainLeft(busTrack.getStereoPan()),
                                    trackPanLawGainRight(busTrack.getStereoPan()));
            addStereoScratchToDeviceOutputs(scratch,
                                            numSamples,
                                            destOutFrame0,
                                            numOutputChannels,
                                            outputChannelData,
                                            1.0f);
        }
        return;
    }

    const float gL = trackPanLawGainLeft(busTrack.getStereoPan());
    const float gR = trackPanLawGainRight(busTrack.getStereoPan());

    if (numOutputChannels == 1)
    {
        float* d = outputChannelData[0];
        if (d != nullptr && busScratchStereo[0] != nullptr && busScratchStereo[1] != nullptr)
        {
            const float* l = busScratchStereo[0] + destOutFrame0;
            const float* r = busScratchStereo[1] + destOutFrame0;
            float* dest = d + destOutFrame0;
            for (int i = 0; i < numSamples; ++i)
            {
                dest[i] += effectiveGain * 0.5f * (gL * l[i] + gR * r[i]);
            }
        }
        return;
    }

    if (numOutputChannels >= 1 && busScratchStereo[0] != nullptr)
    {
        float* d0 = outputChannelData[0];
        if (d0 != nullptr)
        {
            juce::FloatVectorOperations::addWithMultiply(
                d0 + destOutFrame0, busScratchStereo[0] + destOutFrame0, effectiveGain * gL, numSamples);
        }
    }
    if (numOutputChannels >= 2 && busScratchStereo[1] != nullptr)
    {
        float* d1 = outputChannelData[1];
        if (d1 != nullptr)
        {
            juce::FloatVectorOperations::addWithMultiply(
                d1 + destOutFrame0, busScratchStereo[1] + destOutFrame0, effectiveGain * gR, numSamples);
        }
    }
}

void clearStereoScratch(float* scratchL, float* scratchR, const int numSamples) noexcept
{
    if (numSamples <= 0)
    {
        return;
    }
    if (scratchL != nullptr)
    {
        juce::FloatVectorOperations::clear(scratchL, numSamples);
    }
    if (scratchR != nullptr)
    {
        juce::FloatVectorOperations::clear(scratchR, numSamples);
    }
}

void addPostStripStageToDeviceOutputs(float* const* stageStereo,
                                      const int destOutFrame0,
                                      const int numSamples,
                                      const int numOutputChannels,
                                      float* const* outputChannelData) noexcept
{
    addStereoScratchToDeviceOutputs(
        stageStereo, numSamples, destOutFrame0, numOutputChannels, outputChannelData, 1.0f);
}

void addPostStripStageToBus(float* stageL,
                            float* stageR,
                            float* busL,
                            float* busR,
                            const int destOutFrame0,
                            const int numSamples,
                            const float gain) noexcept
{
    if (numSamples <= 0 || gain <= 0.0f)
    {
        return;
    }
    if (busL != nullptr && stageL != nullptr)
    {
        juce::FloatVectorOperations::addWithMultiply(
            busL + destOutFrame0, stageL + destOutFrame0, gain, numSamples);
    }
    if (busR != nullptr && stageR != nullptr)
    {
        juce::FloatVectorOperations::addWithMultiply(
            busR + destOutFrame0, stageR + destOutFrame0, gain, numSamples);
    }
}

namespace
{
    void addClipRunToStereoScratch(const AudioClip& clip,
                                   const int offInMaterial,
                                   const int run,
                                   const int outFrame0,
                                   float* scratchL,
                                   float* scratchR,
                                   const float trackGain,
                                   const float stereoPan) noexcept
    {
        float* const scratchPtrs[2] = { scratchL, scratchR };
        addClipRunToOutputs(clip,
                            offInMaterial,
                            run,
                            outFrame0,
                            2,
                            scratchPtrs,
                            trackGain,
                            stereoPan);
    }

    void addStereoScratchToStereoScratch(float* destL,
                                         float* destR,
                                         const float* srcL,
                                         const float* srcR,
                                         const int outFrame0,
                                         const int run) noexcept
    {
        if (destL != nullptr && srcL != nullptr)
        {
            juce::FloatVectorOperations::add(destL + outFrame0, srcL + outFrame0, run);
        }
        if (destR != nullptr && srcR != nullptr)
        {
            juce::FloatVectorOperations::add(destR + outFrame0, srcR + outFrame0, run);
        }
    }

    /// Add processed CHAIN scratch (data at [0, run)) into the stage at `destFrame0`. The offset
    /// applies to the DESTINATION only: the insert chain always processes its scratch from sample
    /// 0, so reading the source at the destination offset (what `addStereoScratchToStereoScratch`
    /// does) would add stale scratch content whenever `destFrame0 > 0` — a real defect on the
    /// cycle-wrap second segment of an insert-active audio row, fixed with this helper (the
    /// legacy device-output path `addStereoScratchToDeviceOutputs` always read from 0 correctly).
    void addChainScratchToStageAtDest(float* destL,
                                      float* destR,
                                      const float* srcL,
                                      const float* srcR,
                                      const int destFrame0,
                                      const int run) noexcept
    {
        if (destL != nullptr && srcL != nullptr)
        {
            juce::FloatVectorOperations::add(destL + destFrame0, srcL, run);
        }
        if (destR != nullptr && srcR != nullptr)
        {
            juce::FloatVectorOperations::add(destR + destFrame0, srcR, run);
        }
    }
} // namespace

void renderAudioTrackPostStripToStereoScratch(const SessionSnapshot& sessionSnap,
                                              const std::int64_t timelineStartAudible,
                                              const int audibleRun,
                                              const int destOutFrame0,
                                              float* stageL,
                                              float* stageR,
                                              PluginInsertHost* pluginHost,
                                              const TrackId omitClipPlaybackForTrack,
                                              const std::int64_t timelineEnd,
                                              const int trackIndex,
                                              PreGainRampState* const preGainRamp,
                                              const SoloMuteView* const soloView,
                                              const bool feedSilenceOnly) noexcept
{
    // Serial wrapper: resolve the chain entry and the host's shared buffers, then run the same
    // strip core the render-pool jobs run (one DSP implementation, Stage A1).
    AudioStripInsertAccess access;
    std::shared_ptr<const PluginAudioThreadMap> map; // keeps the entry alive for this call
    if (pluginHost != nullptr && trackIndex >= 0 && trackIndex < sessionSnap.getNumTracks())
    {
        map = pluginHost->audioThread_acquireMapForBlock();
        if (map != nullptr)
        {
            access.host = pluginHost;
            access.entry = PluginInsertHost::audioThread_findEntry(*map, sessionSnap.getTrack(trackIndex).getId());
            access.chainScratch = pluginHost->audioThread_getScratchWritePointers();
            access.chainScratchCapacity = pluginHost->audioThread_sharedChainScratchCapacity();
            access.chainMidiScratch = &pluginHost->audioThread_sharedChainMidiScratch();
            access.laneIndex = PluginInsertHost::kCallbackProcessingLane;
        }
    }
    renderAudioTrackPostStripToStereoScratchWithChainAccess(sessionSnap, timelineStartAudible,
                                                            audibleRun, destOutFrame0, stageL,
                                                            stageR, access, omitClipPlaybackForTrack,
                                                            timelineEnd, trackIndex, preGainRamp,
                                                            soloView, feedSilenceOnly);
}

void renderAudioTrackPostStripToStereoScratchWithChainAccess(const SessionSnapshot& sessionSnap,
                                                             const std::int64_t timelineStartAudible,
                                                             const int audibleRun,
                                                             const int destOutFrame0,
                                                             float* stageL,
                                                             float* stageR,
                                                             const AudioStripInsertAccess& access,
                                                             const TrackId omitClipPlaybackForTrack,
                                                             const std::int64_t timelineEnd,
                                                             const int trackIndex,
                                                             PreGainRampState* const preGainRamp,
                                                             const SoloMuteView* const soloView,
                                                             const bool feedSilenceOnly) noexcept
{
    if (audibleRun <= 0 || stageL == nullptr || stageR == nullptr || trackIndex < 0
        || trackIndex >= sessionSnap.getNumTracks())
    {
        return;
    }

    const Track& tr = sessionSnap.getTrack(trackIndex);
    if (tr.getKind() != TrackKind::Audio)
    {
        return;
    }
    if (omitClipPlaybackForTrack != kInvalidTrackId && tr.getId() == omitClipPlaybackForTrack)
    {
        return;
    }
    if (tr.isTrackOff())
    {
        return;
    }
    const bool effectiveMuted = solo_mute_view::effectiveTrackMuted(soloView, tr);
    const float storedFaderGain = tr.getChannelFaderGain();
    const float effectiveGain = effectiveMuted ? 0.0f : storedFaderGain;
    if (!effectiveMuted && storedFaderGain <= 0.0f)
    {
        return;
    }

    // Pre-gain: BEFORE Pre inserts (equal on all channels; stereo balance untouched).
    // Ramped across this segment when a live adjustment changed the target (see header).
    const float preGainTarget = trackPreGainLinear(tr);
    const float preGainStart = exchangePreGainRampStart(preGainRamp, trackIndex, preGainTarget);
    const bool preGainRamping = std::fabs(preGainStart - preGainTarget) > 1.0e-6f;

    const std::vector<PlacedClip>& lane = tr.getPlacedClips();
    // Same gate as `audioThread_hasActivePluginForTrack`, resolved on the caller's entry.
    const bool useInsert = access.host != nullptr && access.entry != nullptr
                           && PluginInsertHost::audioThread_entryHasActiveSlot(*access.entry);
    if (feedSilenceOnly)
    {
        // Same zero-input chain as a gap, for the whole call. Used while transport is stopped
        // or paused so the tail decays in real time. No clip samples, no event gain or fades.
        if (useInsert && effectiveGain > 0.0f && access.buffersUsable())
        {
            int done = 0;
            while (done < audibleRun)
            {
                const int run = juce::jmin(audibleRun - done, access.chainScratchCapacity);
                float* const* scratch = access.chainScratch;
                clearStereoScratch(scratch[0], scratch[1], run);
                const int destFrame = destOutFrame0 + done;
                access.host->audioThread_processEntryChain(*access.entry, InsertStage::Pre, run,
                                                           scratch, access.chainScratchCapacity,
                                                           *access.chainMidiScratch, access.laneIndex);
                scaleStereoScratch(scratch, run, effectiveGain);
                access.host->audioThread_processEntryChain(*access.entry, InsertStage::Post, run,
                                                           scratch, access.chainScratchCapacity,
                                                           *access.chainMidiScratch, access.laneIndex);
                multiplyStereoScratchLR(scratch,
                                        run,
                                        trackPanLawGainLeft(tr.getStereoPan()),
                                        trackPanLawGainRight(tr.getStereoPan()));
                addChainScratchToStageAtDest(stageL, stageR, scratch[0], scratch[1], destFrame, run);
                done += run;
            }
        }
        return;
    }
    std::int64_t t = timelineStartAudible;
    int out0 = 0;
    while (out0 < audibleRun)
    {
        const int row = findCoveringRowIndexInLane(lane, t);
        const std::int64_t nextB = minBoundaryStrictlyAfterInLane(lane, t, timelineEnd);
        jassert(nextB > t);
        int run = static_cast<int>(juce::jmin(
            static_cast<std::int64_t>(audibleRun - out0), nextB - t));
        jassert(run > 0);

        if (row >= 0)
        {
            const PlacedClip& p = lane[(size_t)row];
            const AudioClip& c = p.getAudioClip();
            const std::int64_t rel = t - p.getStartSample();
            jassert(rel >= 0);
            jassert(rel + static_cast<std::int64_t>(run) <= p.getEffectiveLengthSamples());
            const int off = static_cast<int>(rel + p.getLeftTrimSamples());
            jassert(off >= 0);
            jassert(off + run <= c.getNumSamples());
            const int destFrame = destOutFrame0 + out0;

            // Segment-local pre-gain ramp endpoints (constant == target when not ramping).
            const float pre0 = preGainRamping
                                   ? preGainStart + (preGainTarget - preGainStart)
                                                        * ((float)out0 / (float)audibleRun)
                                   : preGainTarget;
            const float pre1 = preGainRamping
                                   ? preGainStart + (preGainTarget - preGainStart)
                                                        * ((float)(out0 + run) / (float)audibleRun)
                                   : preGainTarget;

            // Event gain × fade, once, before pre-gain. Same rule as the summing renderer.
            const float eventLin = p.getEventGainLinear();
            const bool eventVaries = !event_amplitude::isConstantOverRun(
                rel, run, p.getEffectiveLengthSamples(), p.getFadeInSamples(), p.getFadeOutSamples());
            const float dryFader = (eventLin == 1.0f) ? effectiveGain : effectiveGain * eventLin;

            if (useInsert && effectiveGain > 0.0f)
            {
                if (access.buffersUsable())
                {
                    float* const* scratch = access.chainScratch;
                    clearStereoScratch(scratch[0], scratch[1], juce::jmin(run, access.chainScratchCapacity));
                    copyClipRunToStereoScratch(c, off, run, scratch[0], scratch[1]);
                    applyEventAmplitudeToStereo(scratch[0],
                                                scratch[1],
                                                run,
                                                rel,
                                                p.getEffectiveLengthSamples(),
                                                p.getEventGainDb(),
                                                p.getFadeInSamples(),
                                                p.getFadeOutSamples());
                    if (preGainRamping)
                    {
                        scaleStereoScratchRamped(scratch, run, pre0, pre1);
                    }
                    else if (preGainTarget != 1.0f)
                    {
                        scaleStereoScratch(scratch, run, preGainTarget);
                    }
                    access.host->audioThread_processEntryChain(*access.entry, InsertStage::Pre, run,
                                                               scratch, access.chainScratchCapacity,
                                                               *access.chainMidiScratch, access.laneIndex);
                    scaleStereoScratch(scratch, run, effectiveGain);
                    access.host->audioThread_processEntryChain(*access.entry, InsertStage::Post, run,
                                                               scratch, access.chainScratchCapacity,
                                                               *access.chainMidiScratch, access.laneIndex);
                    multiplyStereoScratchLR(scratch,
                                            run,
                                            trackPanLawGainLeft(tr.getStereoPan()),
                                            trackPanLawGainRight(tr.getStereoPan()));
                    // Chain data lives at scratch[0, run): add it at the stage's destination
                    // offset (dest-offset-only — see `addChainScratchToStageAtDest`).
                    addChainScratchToStageAtDest(
                        stageL, stageR, scratch[0], scratch[1], destFrame, run);
                }
            }
            else if (eventVaries)
            {
                float* const stagePtrs[2] = { stageL, stageR };
                addClipRunToOutputsWithEventEnvelope(c, off, run, destFrame, 2, stagePtrs,
                                                     effectiveGain, tr.getStereoPan(), pre0, pre1, rel,
                                                     p.getEffectiveLengthSamples(),
                                                     p.getEventGainDb(), p.getFadeInSamples(),
                                                     p.getFadeOutSamples());
            }
            else if (preGainRamping)
            {
                float* const stagePtrs[2] = { stageL, stageR };
                addClipRunToOutputsPreGainRamped(c, off, run, destFrame, 2, stagePtrs,
                                                 dryFader, tr.getStereoPan(), pre0, pre1);
            }
            else
            {
                // Dry path: constant event gain folds with pre-gain and the fader (still once).
                addClipRunToStereoScratch(c, off, run, destFrame, stageL, stageR,
                                          dryFader * preGainTarget, tr.getStereoPan());
            }
        }
        else if (useInsert && effectiveGain > 0.0f && access.buffersUsable())
        {
            // Same rule as the summing renderer: no covering event still feeds zeros through
            // an active chain so the tail reaches this stage and, after the fan, sends and
            // the master. Event gain and fades are not applied. Mute and Off still skip.
            float* const* scratch = access.chainScratch;
            clearStereoScratch(scratch[0], scratch[1], juce::jmin(run, access.chainScratchCapacity));
            const int destFrame = destOutFrame0 + out0;
            access.host->audioThread_processEntryChain(*access.entry, InsertStage::Pre, run,
                                                       scratch, access.chainScratchCapacity,
                                                       *access.chainMidiScratch, access.laneIndex);
            scaleStereoScratch(scratch, run, effectiveGain);
            access.host->audioThread_processEntryChain(*access.entry, InsertStage::Post, run,
                                                       scratch, access.chainScratchCapacity,
                                                       *access.chainMidiScratch, access.laneIndex);
            multiplyStereoScratchLR(scratch,
                                    run,
                                    trackPanLawGainLeft(tr.getStereoPan()),
                                    trackPanLawGainRight(tr.getStereoPan()));
            addChainScratchToStageAtDest(stageL, stageR, scratch[0], scratch[1], destFrame, run);
        }
        t += run;
        out0 += run;
    }
    jassert(out0 == audibleRun);
}

void renderLiveInputTrackPostStripToStereoScratch(const Track& tr,
                                                  const int trackIndex,
                                                  const float* inA,
                                                  const float* inB,
                                                  const int numSamples,
                                                  float* stageL,
                                                  float* stageR,
                                                  PluginInsertHost* pluginHost,
                                                  PreGainRampState* const preGainRamp,
                                                  const SoloMuteView* const soloView) noexcept
{
    if (numSamples <= 0 || stageL == nullptr || stageR == nullptr)
    {
        return;
    }
    if (tr.getKind() != TrackKind::Audio || tr.isTrackOff())
    {
        return;
    }
    // Solo silences non-included tracks' MONITORING the same way it silences their clip playback
    // (the monitor signal flows through this same strip); recording capture stays raw/pre-strip,
    // so a take is never discarded or attenuated because its monitoring was solo-silenced.
    const bool effectiveMuted = solo_mute_view::effectiveTrackMuted(soloView, tr);
    const float storedFaderGain = tr.getChannelFaderGain();
    const float effectiveGain = effectiveMuted ? 0.0f : storedFaderGain;
    if (!effectiveMuted && storedFaderGain <= 0.0f)
    {
        return;
    }

    // Same pre-gain placement and ramp discipline as the clip renderers: BEFORE Pre inserts,
    // equal on all channels, ramped across the block on live adjustment.
    const float preGainTarget = trackPreGainLinear(tr);
    const float preGainStart = exchangePreGainRampStart(preGainRamp, trackIndex, preGainTarget);
    const bool preGainRamping = std::fabs(preGainStart - preGainTarget) > 1.0e-6f;

    const bool useInsert
        = pluginHost != nullptr && pluginHost->audioThread_hasActivePluginForTrack(tr.getId());

    if (useInsert && effectiveGain > 0.0f)
    {
        // Insert path — identical stage order to the clip insert path: source → pre-gain →
        // Pre inserts → fader → Post inserts → pan → accumulate into stage. Unresolved/None input
        // (`inA == nullptr`) keeps the cleared scratch as a silent source so insert tails ring out.
        pluginHost->audioThread_clearScratch(PluginInsertHost::kInsertChannels, numSamples);
        if (float* const* scratch = pluginHost->audioThread_getScratchWritePointers())
        {
            if (inA != nullptr)
            {
                // Mono source: duplicate to L/R exactly like a mono clip; the pan law downstream
                // keeps the level consistent (no unintended doubling).
                juce::FloatVectorOperations::copy(scratch[0], inA, numSamples);
                juce::FloatVectorOperations::copy(scratch[1], inB != nullptr ? inB : inA, numSamples);
            }
            if (preGainRamping)
            {
                scaleStereoScratchRamped(scratch, numSamples, preGainStart, preGainTarget);
            }
            else if (preGainTarget != 1.0f)
            {
                scaleStereoScratch(scratch, numSamples, preGainTarget);
            }
            pluginHost->audioThread_processChainForTrack(tr.getId(), InsertStage::Pre, numSamples);
            scaleStereoScratch(scratch, numSamples, effectiveGain);
            pluginHost->audioThread_processChainForTrack(tr.getId(), InsertStage::Post, numSamples);
            multiplyStereoScratchLR(scratch,
                                    numSamples,
                                    trackPanLawGainLeft(tr.getStereoPan()),
                                    trackPanLawGainRight(tr.getStereoPan()));
            addStereoScratchToStereoScratch(stageL, stageR, scratch[0], scratch[1], 0, numSamples);
        }
        return;
    }

    // Dry path (no active inserts, or muted): silence and zero gain contribute nothing.
    if (effectiveGain <= 0.0f || inA == nullptr)
    {
        return;
    }
    const float gL = effectiveGain * trackPanLawGainLeft(tr.getStereoPan());
    const float gR = effectiveGain * trackPanLawGainRight(tr.getStereoPan());
    const float* const srcB = inB != nullptr ? inB : inA;
    if (preGainRamping)
    {
        const float step = (preGainTarget - preGainStart) / (float)numSamples;
        float pre = preGainStart;
        for (int i = 0; i < numSamples; ++i)
        {
            stageL[i] += inA[i] * pre * gL;
            stageR[i] += srcB[i] * pre * gR;
            pre += step;
        }
    }
    else
    {
        juce::FloatVectorOperations::addWithMultiply(stageL, inA, preGainTarget * gL, numSamples);
        juce::FloatVectorOperations::addWithMultiply(stageR, srcB, preGainTarget * gR, numSamples);
    }
}

void renderInstrumentPostStripToStereoScratch(ExperimentalInstrumentHost* host,
                                              const Track& track,
                                              float* stageL,
                                              float* stageR,
                                              const int destOutFrame0,
                                              const int numSamples,
                                              PluginInsertHost* pluginHost,
                                              ExperimentalInstrumentHost* auditionHost,
                                              const SoloMuteView* const soloView) noexcept
{
    // Serial wrapper: resolve the chain entry and the host's shared buffers, then run the same
    // strip core the render-pool jobs run (one DSP implementation, Stage A2).
    AudioStripInsertAccess access;
    std::shared_ptr<const PluginAudioThreadMap> map; // keeps the entry alive for this call
    if (pluginHost != nullptr)
    {
        map = pluginHost->audioThread_acquireMapForBlock();
        if (map != nullptr)
        {
            access.host = pluginHost;
            access.entry = PluginInsertHost::audioThread_findEntry(*map, track.getId());
            access.chainScratch = pluginHost->audioThread_getScratchWritePointers();
            access.chainScratchCapacity = pluginHost->audioThread_sharedChainScratchCapacity();
            access.chainMidiScratch = &pluginHost->audioThread_sharedChainMidiScratch();
            access.laneIndex = PluginInsertHost::kCallbackProcessingLane;
        }
    }
    renderInstrumentPostStripToStereoScratchWithChainAccess(host, track, stageL, stageR,
                                                            destOutFrame0, numSamples, access,
                                                            auditionHost, soloView);
}

void renderInstrumentPostStripToStereoScratchWithChainAccess(
    ExperimentalInstrumentHost* host,
    const Track& track,
    float* stageL,
    float* stageR,
    const int destOutFrame0,
    const int numSamples,
    const AudioStripInsertAccess& access,
    ExperimentalInstrumentHost* auditionHost,
    const SoloMuteView* const soloView) noexcept
{
    if (host == nullptr || numSamples <= 0 || stageL == nullptr || stageR == nullptr)
    {
        return;
    }
    clearStereoScratch(stageL, stageR, numSamples);
    if (track.isTrackOff())
    {
        return;
    }
    // Mute and a fader at −∞ both fold the host's output with gain 0 — the instrument itself keeps
    // processing (MIDI consumed, state follows the transport) exactly like an audible row. Only a
    // track that is OFF skips the host. Solo layers on top the same way (effective mute).
    const bool effectiveMuted = solo_mute_view::effectiveTrackMuted(soloView, track);
    const float storedFaderGain = track.getChannelFaderGain();
    const float effectiveGain = effectiveMuted ? 0.0f : juce::jmax(0.0f, storedFaderGain);

    // Same gate as `audioThread_hasActivePluginForTrack`, resolved on the caller's entry.
    const bool useInsert = access.host != nullptr && access.entry != nullptr
                           && PluginInsertHost::audioThread_entryHasActiveSlot(*access.entry);

    if (useInsert && effectiveGain > 0.0f)
    {
        if (access.buffersUsable())
        {
            float* const* scratch = access.chainScratch;
            clearStereoScratch(scratch[0], scratch[1],
                               juce::jmin(numSamples, access.chainScratchCapacity));
            mixExperimentalInstrumentAfterTracks(
                host, scratch, 2, numSamples, 1.0f, kTrackStereoPanCenter);
            if (auditionHost != nullptr && auditionHost != host)
            {
                // P2 Secondary audition: same generation stage, same strip downstream.
                mixExperimentalInstrumentAfterTracks(
                    auditionHost, scratch, 2, numSamples, 1.0f, kTrackStereoPanCenter);
            }
            access.host->audioThread_processEntryChain(*access.entry, InsertStage::Pre, numSamples,
                                                       scratch, access.chainScratchCapacity,
                                                       *access.chainMidiScratch, access.laneIndex);
            scaleStereoScratch(scratch, numSamples, effectiveGain);
            access.host->audioThread_processEntryChain(*access.entry, InsertStage::Post, numSamples,
                                                       scratch, access.chainScratchCapacity,
                                                       *access.chainMidiScratch, access.laneIndex);
            multiplyStereoScratchLR(scratch,
                                    numSamples,
                                    trackPanLawGainLeft(track.getStereoPan()),
                                    trackPanLawGainRight(track.getStereoPan()));
            // Chain data lives at scratch[0, numSamples): add it at the stage's destination
            // offset (dest-offset-only — see `addChainScratchToStageAtDest`; all current callers
            // pass destOutFrame0 == 0, identical to the legacy source-and-dest-offset add).
            addChainScratchToStageAtDest(
                stageL, stageR, scratch[0], scratch[1], destOutFrame0, numSamples);
        }
        return;
    }

    float* const stagePtrs[2] = { stageL, stageR };
    mixExperimentalInstrumentAfterTracks(
        host, stagePtrs, 2, numSamples, effectiveGain, track.getStereoPan());
    if (auditionHost != nullptr && auditionHost != host)
    {
        // P2 Secondary audition (no inserts active): identical fader/mute/pan fold as `host`.
        mixExperimentalInstrumentAfterTracks(
            auditionHost, stagePtrs, 2, numSamples, effectiveGain, track.getStereoPan());
    }
    juce::ignoreUnused(destOutFrame0);
}

void applyBusPostChannelStripFromInputToStage(const Track& busTrack,
                                              float* const* busInputStereo,
                                              float* stageL,
                                              float* stageR,
                                              const int destOutFrame0,
                                              const int numSamples,
                                              PluginInsertHost* pluginHost,
                                              const SoloMuteView* const soloView) noexcept
{
    if (numSamples <= 0 || busInputStereo == nullptr || stageL == nullptr || stageR == nullptr)
    {
        return;
    }
    if (busTrack.isTrackOff())
    {
        clearStereoScratch(stageL, stageR, numSamples);
        return;
    }

    const bool effectiveMuted = solo_mute_view::effectiveTrackMuted(soloView, busTrack);
    const float storedFaderGain = busTrack.getChannelFaderGain();
    const float effectiveGain = effectiveMuted ? 0.0f : storedFaderGain;
    if (!effectiveMuted && storedFaderGain <= 0.0f)
    {
        clearStereoScratch(stageL, stageR, numSamples);
        return;
    }

    const bool useInsert = pluginHost != nullptr
                           && pluginHost->audioThread_hasActivePluginForTrack(busTrack.getId());

    if (useInsert && effectiveGain > 0.0f)
    {
        pluginHost->audioThread_clearScratch(PluginInsertHost::kInsertChannels, numSamples);
        if (float* const* scratch = pluginHost->audioThread_getScratchWritePointers())
        {
            if (scratch[0] != nullptr && scratch[1] != nullptr && busInputStereo[0] != nullptr
                && busInputStereo[1] != nullptr)
            {
                juce::FloatVectorOperations::copy(scratch[0] + destOutFrame0,
                                                  busInputStereo[0] + destOutFrame0,
                                                  numSamples);
                juce::FloatVectorOperations::copy(scratch[1] + destOutFrame0,
                                                  busInputStereo[1] + destOutFrame0,
                                                  numSamples);
            }
            pluginHost->audioThread_processChainForTrack(busTrack.getId(), InsertStage::Pre, numSamples);
            scaleStereoScratch(scratch, numSamples, effectiveGain);
            pluginHost->audioThread_processChainForTrack(busTrack.getId(), InsertStage::Post, numSamples);
            multiplyStereoScratchLR(scratch,
                                    numSamples,
                                    trackPanLawGainLeft(busTrack.getStereoPan()),
                                    trackPanLawGainRight(busTrack.getStereoPan()));
            juce::FloatVectorOperations::copy(stageL + destOutFrame0, scratch[0] + destOutFrame0, numSamples);
            juce::FloatVectorOperations::copy(stageR + destOutFrame0, scratch[1] + destOutFrame0, numSamples);
        }
        return;
    }

    const float gL = trackPanLawGainLeft(busTrack.getStereoPan());
    const float gR = trackPanLawGainRight(busTrack.getStereoPan());
    if (busInputStereo[0] != nullptr)
    {
        juce::FloatVectorOperations::copy(stageL + destOutFrame0,
                                          busInputStereo[0] + destOutFrame0,
                                          numSamples);
        juce::FloatVectorOperations::multiply(stageL + destOutFrame0, effectiveGain * gL, numSamples);
    }
    else
    {
        juce::FloatVectorOperations::clear(stageL + destOutFrame0, numSamples);
    }
    if (busInputStereo[1] != nullptr)
    {
        juce::FloatVectorOperations::copy(stageR + destOutFrame0,
                                          busInputStereo[1] + destOutFrame0,
                                          numSamples);
        juce::FloatVectorOperations::multiply(stageR + destOutFrame0, effectiveGain * gR, numSamples);
    }
    else
    {
        juce::FloatVectorOperations::clear(stageR + destOutFrame0, numSamples);
    }
}

void fanPostStripStageToDryAndSends(float* stageL,
                                    float* stageR,
                                    const int destOutFrame0,
                                    const int numSamples,
                                    const int dryBusIndex,
                                    const std::vector<RoutingPlan::SendTap>& sends,
                                    const RoutingPlan& plan) noexcept
{
    if (numSamples <= 0 || stageL == nullptr || stageR == nullptr)
    {
        return;
    }
    if (dryBusIndex >= 0 && dryBusIndex < static_cast<int>(plan.busScratchL.size()))
    {
        addPostStripStageToBus(stageL,
                               stageR,
                               plan.busScratchL[(size_t)dryBusIndex],
                               plan.busScratchR[(size_t)dryBusIndex],
                               destOutFrame0,
                               numSamples,
                               1.0f);
    }
    for (const RoutingPlan::SendTap& tap : sends)
    {
        if (tap.destBusIndex < 0 || tap.amountLinear <= 0.0f
            || tap.destBusIndex >= static_cast<int>(plan.busScratchL.size()))
        {
            continue;
        }
        addPostStripStageToBus(stageL,
                               stageR,
                               plan.busScratchL[(size_t)tap.destBusIndex],
                               plan.busScratchR[(size_t)tap.destBusIndex],
                               destOutFrame0,
                               numSamples,
                               tap.amountLinear);
    }
}

} // namespace playback_mix_helpers

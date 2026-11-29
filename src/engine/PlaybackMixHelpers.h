#pragma once

#include "domain/Track.h"
#include "engine/RoutingPlan.h"
#include "engine/SoloMuteView.h"
#include "plugins/PluginInsertHost.h"

#include <array>
#include <bit>
#include <cstdint>
#include <vector>

class AudioClip;
class ExperimentalInstrumentHost;
class PlacedClip;
class SessionSnapshot;

struct ExperimentalInstrumentPlaybackEntry;
struct ExperimentalInstrumentPlaybackSnapshot;

namespace playback_mix_helpers
{

// ---------------------------------------------------------------------------
// Pre-gain ramp state — click-free LIVE pre-gain adjustment (see Track::getPreGainDb)
// ---------------------------------------------------------------------------
// The audio-lane renderers scale the clip signal by the track's pre-gain (dB → linear) BEFORE the
// Pre inserts. A live UI change would otherwise step the gain at a block boundary (audible click),
// so the engine hands the renderers this fixed-size, allocation-free array of the LAST-APPLIED
// linear pre-gain per track index. When the snapshot's target differs from the last-applied value,
// the renderer ramps linearly across the current block segment and stores the target. `-1` marks
// "not yet primed": the first render after prepare/restart applies the target directly — a saved
// nonzero pre-gain therefore never fades in at playback start. Offline mixdown passes `nullptr`
// (the value cannot change mid-render; the target applies as a constant from the first sample).
// Audio-thread contract: plain float array, no locks, no allocation; owned by `PlaybackEngine`
// and touched only from the audio callback (or the gated offline render).
struct PreGainRampState
{
    static constexpr int kMaxTracks = 1024;
    std::array<float, kMaxTracks> lastAppliedLinear;

    PreGainRampState() noexcept { reset(); }
    /// [Prepare/restart] All tracks back to "unprimed" (next render jumps straight to target).
    void reset() noexcept { lastAppliedLinear.fill(-1.0f); }
};

// ---------------------------------------------------------------------------
// Live input monitoring — runtime-only per-track monitor state (Monitor button)
// ---------------------------------------------------------------------------
// Published by `PlaybackEngine` on the message thread as an immutable snapshot (atomic
// shared_ptr, same discipline as `RoutingPlan`); the audio callback holds one acquire-loaded view
// per block. Deliberately OUTSIDE `SessionSnapshot`: Monitor is a runtime control — it is never
// persisted, never enters musical undo history, and defaults to OFF on project open. A monitored
// Audio track takes the selected live device input as its signal (through the normal strip:
// pre-gain → Pre inserts → fader/mute → Post inserts → pan → routing/sends) and its timeline
// clips are suppressed while monitoring; recording capture stays raw (pre-strip). Offline
// mixdown never receives a monitor snapshot, so exports render clips regardless of Monitor.
struct LiveInputMonitorSnapshot
{
    static constexpr int kMaxMonitoredTracks = 32;
    int count = 0;
    std::array<TrackId, kMaxMonitoredTracks> trackIds{};

    [[nodiscard]] bool contains(const TrackId id) const noexcept
    {
        for (int i = 0; i < count; ++i)
        {
            if (trackIds[(size_t)i] == id)
            {
                return true;
            }
        }
        return false;
    }
};

// ---------------------------------------------------------------------------
// Physical → packed input-channel mapping (sparse enables)
// ---------------------------------------------------------------------------
// The device callback's `inputChannelData` contains packed ENABLED channels only. With sparse
// enables (e.g. only physical inputs 2 and 5 on), the packed position of physical channel N is
// the count of enabled channels below N. `-1` = channel invalid or not enabled (assignment
// unresolved on this device — caller supplies silence, never a substitute input).
[[nodiscard]] inline int packedActiveInputPositionForPhysical(const std::uint64_t activeInputMask,
                                                              const int physical) noexcept
{
    if (physical < 0 || physical >= 64 || (activeInputMask & (1ull << physical)) == 0)
    {
        return -1;
    }
    return std::popcount(activeInputMask & ((1ull << physical) - 1ull));
}

/// Last `TrackKind::Master` row in timeline order (canonical Stereo Out bus).
[[nodiscard]] const Track* findCanonicalMasterTrack(const SessionSnapshot& snap) noexcept;

[[nodiscard]] int findCoveringRowIndexInLane(const std::vector<PlacedClip>& lane,
                                             std::int64_t t) noexcept;

[[nodiscard]] std::int64_t minBoundaryStrictlyAfterInLane(const std::vector<PlacedClip>& lane,
                                                          std::int64_t t,
                                                          std::int64_t timelineEnd) noexcept;

void addClipRunToOutputs(const AudioClip& clip,
                         int offInMaterial,
                         int run,
                         int outFrame0,
                         int numOutChannels,
                         float* const* outputChannelData,
                         float trackGain,
                         float stereoPan) noexcept;

void copyClipRunToStereoScratch(const AudioClip& clip,
                                int offInMaterial,
                                int run,
                                float* scratchL,
                                float* scratchR) noexcept;

void multiplyStereoScratchLR(float* const* scratchPtrs, int run, float gainL, float gainR) noexcept;

/// Event gain × linear fade-in / fade-out on a stereo scratch run, the clip-level amplitude stage
/// of every audio render path. `rel0` is the run's first sample relative to the event start.
/// Unity (0 dB, no fades) leaves the buffer untouched. No allocation.
void applyEventAmplitudeToStereo(float* scratchL,
                                 float* scratchR,
                                 int run,
                                 std::int64_t rel0,
                                 std::int64_t eventLength,
                                 float gainDb,
                                 std::int64_t fadeInSamples,
                                 std::int64_t fadeOutSamples) noexcept;

void addStereoScratchToDeviceOutputs(float* const* scratchPtrs,
                                     int run,
                                     int outFrame0,
                                     int numOutputChannels,
                                     float* const* outputChannelData,
                                     float trackGain) noexcept;

/// Copy/add post-channel-strip `stage` into `outputChannelData` (mono fold or stereo L/R).
void addPostStripStageToDeviceOutputs(float* const* stageStereo,
                                      int destOutFrame0,
                                      int numSamples,
                                      int numOutputChannels,
                                      float* const* outputChannelData) noexcept;

void scaleStereoScratch(float* const* scratchPtrs, int run, float gain) noexcept;

void mixExperimentalInstrumentAfterTracks(ExperimentalInstrumentHost* host,
                                          float* const* outputChannelData,
                                          int numOutputChannels,
                                          int numSamples,
                                          float instrumentGain,
                                          float stereoPan) noexcept;

[[nodiscard]] const ExperimentalInstrumentPlaybackEntry* findExperimentalInstrumentPlaybackEntry(
    const ExperimentalInstrumentPlaybackSnapshot& snap,
    TrackId trackId) noexcept;

/// Same clip summing / insert path as `PlaybackEngine::audioDeviceIOCallbackWithContext` `renderRun`
/// (timeline slice → device frames starting at `destOutFrame0`). Audio lanes apply the track's
/// pre-gain BEFORE Pre inserts (ramped via `preGainRamp` when non-null; see `PreGainRampState`).
void renderAudioTracksClipSummingForSegment(const SessionSnapshot& sessionSnap,
                                            std::int64_t timelineStartAudible,
                                            int audibleRun,
                                            int destOutFrame0,
                                            int numOutputChannels,
                                            float* const* outputChannelData,
                                            PluginInsertHost* pluginHost,
                                            TrackId omitClipPlaybackForTrack,
                                            std::int64_t timelineEnd,
                                            int onlyTrackIndex = -1,
                                            PreGainRampState* preGainRamp = nullptr,
                                            const LiveInputMonitorSnapshot* monitored = nullptr,
                                            const SoloMuteView* soloView = nullptr,
                                            bool feedSilenceOnly = false) noexcept;

/// [Audio thread] Apply one bus row's channel strip (Pre → fader/mute/off → Post → pan) from stereo
/// `busScratchStereo` (`[0]`/ `[1]` = L/R) into `outputChannelData` at `destOutFrame0` for `numSamples`.
void processBusChannelStripToOutputs(const Track& busTrack,
                                     float* const* busScratchStereo,
                                     int destOutFrame0,
                                     int numSamples,
                                     int numOutputChannels,
                                     float* const* outputChannelData,
                                     PluginInsertHost* pluginHost,
                                     const SoloMuteView* soloView = nullptr) noexcept;

void clearStereoScratch(float* scratchL, float* scratchR, int numSamples) noexcept;

/// Add post-channel-strip stereo (`stage`) into bus scratch at `destOutFrame0` for `numSamples`.
void addPostStripStageToBus(float* stageL,
                            float* stageR,
                            float* busL,
                            float* busR,
                            int destOutFrame0,
                            int numSamples,
                            float gain) noexcept;

// ---------------------------------------------------------------------------
// Stage A1 — audio-row strip core shared by the serial path and the render-pool jobs
// ---------------------------------------------------------------------------
/// Resolved insert-chain access for ONE audio row's strip, EXCLUSIVE to the calling thread for
/// the duration of the call (docs/PARALLEL_AUDIO_AND_READAHEAD_PLAN.md §3.2: no two concurrent
/// jobs may share writable scratch or a mutable transport context).
///   * Serial paths build it from the host's shared scratch / MIDI scratch (callback lane).
///   * Render-pool jobs build it from the engine's per-LANE scratch / MIDI buffers and the
///     entry resolved once per block from `audioThread_acquireMapForBlock` (the callback
///     retains that map until the jobs have joined).
/// `entry == nullptr` means "no insert chain on this row" — the dry path.
struct AudioStripInsertAccess
{
    PluginInsertHost* host = nullptr;
    const PluginAudioThreadMap::Entry* entry = nullptr;
    float* const* chainScratch = nullptr; ///< stereo; capacity `chainScratchCapacity` samples
    int chainScratchCapacity = 0;
    juce::MidiBuffer* chainMidiScratch = nullptr;
    int laneIndex = PluginInsertHost::kCallbackProcessingLane;

    [[nodiscard]] bool buffersUsable() const noexcept
    {
        return chainScratch != nullptr && chainScratch[0] != nullptr && chainScratch[1] != nullptr
               && chainMidiScratch != nullptr && chainScratchCapacity > 0;
    }
};

/// One audio lane: clips → pre-gain → Pre → fader/mute/off → Post → pan → `stageL`/`stageR`
/// (accumulated). Pre-gain is ramped via `preGainRamp` when non-null (see `PreGainRampState`).
/// An interval with no covering clip still runs an active, unmuted chain on zeros, so its tail
/// reaches the stage. `feedSilenceOnly` does that for the whole call (no clip samples) — the
/// stopped/paused callback uses it so the tail keeps moving while the playhead stands still.
/// Event gain and fades scale only clip source. Mute and Off do not run it.
/// Serial wrapper around `renderAudioTrackPostStripToStereoScratchWithChainAccess` (resolves the
/// entry and the host's shared buffers itself).
void renderAudioTrackPostStripToStereoScratch(const SessionSnapshot& sessionSnap,
                                              std::int64_t timelineStartAudible,
                                              int audibleRun,
                                              int destOutFrame0,
                                              float* stageL,
                                              float* stageR,
                                              PluginInsertHost* pluginHost,
                                              TrackId omitClipPlaybackForTrack,
                                              std::int64_t timelineEnd,
                                              int trackIndex,
                                              PreGainRampState* preGainRamp = nullptr,
                                              const SoloMuteView* soloView = nullptr,
                                              bool feedSilenceOnly = false) noexcept;

/// The ONE strip-core body (serial path and render-pool jobs run exactly this code). The caller
/// owns `access` exclusively while the call runs; the chain's transport context must already be
/// set for this segment (entry playhead — jobs via `audioThread_setEntryTransportContext`, serial
/// paths via `audioThread_setProcessTransportContext`).
void renderAudioTrackPostStripToStereoScratchWithChainAccess(const SessionSnapshot& sessionSnap,
                                                             std::int64_t timelineStartAudible,
                                                             int audibleRun,
                                                             int destOutFrame0,
                                                             float* stageL,
                                                             float* stageR,
                                                             const AudioStripInsertAccess& access,
                                                             TrackId omitClipPlaybackForTrack,
                                                             std::int64_t timelineEnd,
                                                             int trackIndex,
                                                             PreGainRampState* preGainRamp = nullptr,
                                                             const SoloMuteView* soloView = nullptr,
                                                             bool feedSilenceOnly = false) noexcept;

/// One MONITORED audio lane: selected live device input → pre-gain → Pre → fader/mute/off →
/// Post → pan → `stageL`/`stageR` (accumulated) — the identical strip order as
/// `renderAudioTrackPostStripToStereoScratch`, with the live input replacing clip playback as the
/// source. Runs every callback (transport stopped, playing or recording); never gated on timeline
/// segments or clips, so inserts (e.g. AmpliTube) process the live input while stopped. `inA` is
/// required; `inB` selects stereo (nullptr = mono source duplicated to L/R like a mono clip, pan
/// law applied downstream — no level doubling). Pass `inA == nullptr` for an unresolved/None
/// assignment: the strip still runs on silence (insert tails keep ringing), producing no input
/// signal. Never used by offline mixdown.
void renderLiveInputTrackPostStripToStereoScratch(const Track& track,
                                                  int trackIndex,
                                                  const float* inA,
                                                  const float* inB,
                                                  int numSamples,
                                                  float* stageL,
                                                  float* stageR,
                                                  PluginInsertHost* pluginHost,
                                                  PreGainRampState* preGainRamp,
                                                  const SoloMuteView* soloView = nullptr) noexcept;

/// Instrument synth → Pre → fader/mute/off → Post → pan into `stageL`/`stageR` (replaces stage segment).
/// P2: `auditionHost` (nullable) is the track's Secondary AUDITION instance — mixed into the SAME
/// generation stage (before inserts/fader/pan) so audition flows through the identical strip. The
/// CALLER passes nullptr while the transport plays (audition is never layered over transport
/// playback, PID-008) and during offline mixdown.
/// Serial wrapper around `renderInstrumentPostStripToStereoScratchWithChainAccess` (resolves the
/// entry and the host's shared buffers itself, callback lane).
void renderInstrumentPostStripToStereoScratch(ExperimentalInstrumentHost* host,
                                              const Track& track,
                                              float* stageL,
                                              float* stageR,
                                              int destOutFrame0,
                                              int numSamples,
                                              PluginInsertHost* pluginHost,
                                              ExperimentalInstrumentHost* auditionHost = nullptr,
                                              const SoloMuteView* soloView = nullptr) noexcept;

/// The ONE instrument-strip core body (Stage A2: serial path and render-pool jobs run exactly
/// this code). Identical semantics to the serial wrapper: the stage segment is CLEARED first;
/// an OFF track renders nothing; a MUTED track (or fader at 0) still lets the instrument host
/// process (MIDI consumed, state follows transport) with the insert chain skipped. The caller
/// owns `access` exclusively while the call runs; the chain's transport context must already be
/// set for this block (jobs via `audioThread_setEntryTransportContext`, serial paths via
/// `audioThread_setProcessTransportContext`). The instrument GENERATION stage must already have
/// run for this block (`audioThread_renderGenerationStageForBlock`) or the host mix step will
/// self-render (same contract as today's serial path).
void renderInstrumentPostStripToStereoScratchWithChainAccess(
    ExperimentalInstrumentHost* host,
    const Track& track,
    float* stageL,
    float* stageR,
    int destOutFrame0,
    int numSamples,
    const AudioStripInsertAccess& access,
    ExperimentalInstrumentHost* auditionHost = nullptr,
    const SoloMuteView* soloView = nullptr) noexcept;

/// Group bus input scratch → post-channel-strip in `stageL`/`stageR` (replaces stage for segment).
void applyBusPostChannelStripFromInputToStage(const Track& busTrack,
                                              float* const* busInputStereo,
                                              float* stageL,
                                              float* stageR,
                                              int destOutFrame0,
                                              int numSamples,
                                              PluginInsertHost* pluginHost,
                                              const SoloMuteView* soloView = nullptr) noexcept;

/// Dry bus += stage; each send bus += stage * amount (post-channel-strip fan-out).
void fanPostStripStageToDryAndSends(float* stageL,
                                    float* stageR,
                                    int destOutFrame0,
                                    int numSamples,
                                    int dryBusIndex,
                                    const std::vector<RoutingPlan::SendTap>& sends,
                                    const RoutingPlan& plan) noexcept;

} // namespace playback_mix_helpers

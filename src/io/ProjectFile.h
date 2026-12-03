#pragma once

// =============================================================================
// ProjectFile — v1 JSON encode/decode for minimal project persistence (io layer)
// =============================================================================
// `sourcePath` must be **relative** under `Audio/` using **forward slashes**, e.g.
// `Audio/take_YYYYMMDD_HHMMSS.wav`. Absolute paths and paths outside `Audio/` are invalid — enforced
// when saving/loading the session in `Session` (not at JSON parse time alone).
// =============================================================================

#include "domain/PlacedClip.h"
#include "domain/Track.h"
#include "plugins/InsertSlotId.h"

#include <juce_core/juce_core.h>

#include <array>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

struct ProjectFileClipV1
{
    PlacedClipId id = kInvalidPlacedClipId;
    std::int64_t startSample = 0;
    juce::String sourcePath;
    // v2: 0 = full material (read path uses `PlacedClip` default); if >0, right-edge **visible** span
    // in samples (clamped to material on load). Omitted in v1 JSON; treated as 0.
    std::int64_t visibleLengthSamples = 0;
    // v4: non-destructive left trim (file indices skipped); 0 = absent in JSON.
    std::int64_t leftTrimSamples = 0;
    // v7: bounds on permissible trim within shared material [start, end) in file indices; omit for full-material.
    std::int64_t materialWindowStartSamples = 0;
    std::int64_t materialWindowEndExclusiveSamples = 0;
    bool hasMaterialWindowInFile = false;
    // Optional user-facing event name (project metadata only; never renames the source file).
    // Empty = absent in JSON; UI falls back to the source file stem.
    juce::String name;
    /// v31: per-placement event gain in dB. Omitted when 0. Absent key loads as 0 dB.
    float eventGainDb = 0.0f;
    /// v31: linear fade-in / fade-out lengths in timeline samples, measured from the current
    /// edges. Omitted when 0. Absent or invalid loads as no fade.
    std::int64_t fadeInSamples = 0;
    std::int64_t fadeOutSamples = 0;
};

struct ProjectFileInsertV1
{
    InsertSlotId slotId = kInvalidInsertSlotId;
    InsertStage stage = InsertStage::Post;
    juce::String pluginVst3Path;
    juce::String pluginIdentifier;
    juce::String pluginStateBase64;
    /// v32: host Active. Omitted when true. Absent (every pre-v32 insert) loads as true — the
    /// insert keeps processing, which is what those projects did. Not the plug-in's bypass.
    bool hostActive = true;
    /// v32: host Bypass. Omitted when false. Absent loads as false. Independent of any bypass
    /// parameter stored inside `pluginStateBase64`.
    bool hostBypassed = false;
};

/// v15: one additive send row (`tap` written as `"postChannelStrip"`).
struct ProjectFileSendV1
{
    TrackId destTrackId = kInvalidTrackId;
    float amount = 0.0f;
    bool enabled = true;
    juce::String tap { "postChannelStrip" };
    /// Inspector slot 0..3; `-1` means assign compactly on load.
    int uiSlotIndex = -1;
};

struct ProjectFileTrackV1
{
    TrackId id = kInvalidTrackId;
    juce::String name;
    /// v13: `"audio"` (default when absent), `"instrument"`, `"group"`, or `"master"`.
    juce::String kind;
    /// v14: main output bus (`Group` or `Master` track id). Omitted on master row.
    TrackId routedOutputTrackId = kInvalidTrackId;
    std::vector<ProjectFileClipV1> clips;
    // v5: linear gain at channel-fader point (mixer). Omitted in JSON when ~ unity (see writer).
    float channelFaderGain = kTrackChannelVolumeUnityGain;
    /// v22: pre-gain in dB applied before Pre inserts and fader on Audio lanes (`preGainDb` JSON
    /// key). Omitted when ~0; absent key (all pre-v22 files) loads as 0.0 = unity — those projects
    /// keep their previous sound exactly. Clamped to [-24,+24] on load (non-finite repaired to 0).
    float preGainDb = kTrackPreGainDbDefault;
    /// v23: audio input assignment (`inputKind` = "none" | "mono" | "stereo" plus `inputChanA` /
    /// `inputChanB` PHYSICAL device input indices). All keys omitted for the legacy-compatible
    /// default (first active device input, mono) — absent keys (all pre-v23 files) load as that
    /// default, so older projects keep their established recording source exactly. Sanitized on
    /// load (inconsistent values repair to the default, never to a different concrete input).
    TrackInputAssignment inputAssignment{};
    /// v24: live MIDI input for Instrument / Midi rows (`midiInput` = "device" | "all",
    /// `midiInputDeviceId`, `midiInputDeviceName`, `midiInputChannel` 1 … 16 — absent = all
    /// channels). All keys omitted for the default `None` — absent keys (every pre-v24 file) load as
    /// None, so opening an older project never creates a MIDI coupling by itself. Identity-based
    /// (JUCE device identifier + the readable name), never a list index; sanitized on load.
    TrackMidiInputAssignment midiInputAssignment{};
    /// Optional stereo pan [-1,+1]; omitted when ~ center (`pan` JSON key).
    float stereoPan = 0.0f;
    /// Skipped entirely by playback (JSON key `"off"`). Omitted when false.
    bool off = false;
    /// Effective output muted at engine; fader untouched (JSON `"muted"`). Omitted when false.
    bool muted = false;
    // v8: legacy single insert (read + migration). v9+ writers emit `inserts` only, not these keys.
    juce::String pluginVst3Path;
    juce::String pluginIdentifier;
    juce::String pluginStateBase64;
    // v9: ordered insert chain (Pre before Post in array order).
    std::vector<ProjectFileInsertV1> inserts;
    /// v15: ordered send list; omitted in JSON when empty.
    std::vector<ProjectFileSendV1> sends;
    /// v17: MIDI output channel (`midiChannel`) — `0` = Any/preserve each event's own channel,
    /// `1 … 16` = remap all outgoing events. Pre-v17 files have no key and load as `0`, which
    /// reproduces their old playback exactly (notes then carried their own channel, in practice 10).
    int midiOutputChannel = kTrackMidiOutputChannelAny;
    /// v18: **MIDI To** (`midiTo`) — id of the Instrument row this `"midi"` track feeds.
    /// Absent key = None (disconnected). Only meaningful when `kind == "midi"`; identity-based
    /// (a missing/non-instrument id is repaired to None on load, never retargeted).
    TrackId midiDestinationTrackId = kInvalidTrackId;
    /// v26: the row's ACTUAL arrangement height in logical px (JSON `rowHeight`). `0` = absent
    /// (every pre-v26 file): the row then uses the project's preset default on load. Values are
    /// clamped to the valid [Micro, safety max] range by the UI apply — a malformed height can
    /// never break layout. UI-only: never affects clip times, routing, Solo memories or musical data.
    int rowHeightPx = 0;
    /// v28: the track's palette colour key (JSON `colour`: "blue" | "teal" | "green" | "ochre" |
    /// "orange" | "red" | "purple"; see `domain/TrackColour.h`). Empty = absent (every pre-v28
    /// file and every default-grey track) → `DefaultGrey`; unknown spellings also load as the
    /// default. Written only when not the default. UI metadata: no effect on audio or clips.
    juce::String colourKey;
};

/// v12: editable tick-domain notes (I3f).
struct ProjectFileExperimentalTimelineNoteV12
{
    int midiNote = 60;
    int velocity = 100;
    /// Note-off velocity 0 … 127. Optional in JSON: projects saved before off-velocity support
    /// load as 64 (no schema bump; the key is simply absent).
    int offVelocity = 64;
    /// 1 … 16 saved as JSON int.
    int channel = 1;
    std::int64_t startTick = 0;
    std::int64_t durationTicks = 240;
    /// In-memory only (undo). Never written or read as JSON, so the project schema stays put.
    std::uint64_t uid = 0;
    bool editorSelected = false;
};

/// v19: one sparse MIDI CC automation point (clip-owned, tick domain of `timelineNotes`).
/// The JSON array key is `ccPoints`; omitted when empty, absent in v18-and-older files → clips
/// load with no CC automation and identical sound (no migration function needed).
struct ProjectFileExperimentalMidiCcPointV19
{
    std::int64_t startTick = 0;
    /// Controller number 0 … 127.
    int controller = 11;
    /// Controller value 0 … 127.
    int value = 0;
    /// Native MIDI channel 1 … 16 (same convention as note `channel`).
    int channel = 1;
    /// `"hold"` or `"linear"` in JSON (`interp`); anything else repairs to hold on load.
    int interpolationToNext = 1;
};

/// v24: one sparse pitch-bend point (clip-owned, tick domain of `timelineNotes`). JSON array key
/// `pitchBend`; omitted when empty, absent in v23-and-older files → no pitch bend, identical sound.
struct ProjectFileExperimentalMidiPitchBendPointV24
{
    std::int64_t startTick = 0;
    /// Raw 14-bit wheel position 0 … 16383 (8192 = centre).
    int value = 8192;
    /// Native MIDI channel 1 … 16.
    int channel = 1;
};

struct ProjectFileExperimentalInstrumentClipV1
{
    std::uint64_t id = 0;
    juce::String name { "MIDI 1" };
    double bpm = 110.0;
    /// I3d1: optional in v11 JSON (default 0); load path may derive length when absent/zero.
    std::int64_t startSamples = 0;
    std::int64_t lengthSamples = 0;
    /// When set: sample where `timelineNotes` tick 0 maps on the session timeline (non-destructive left trim).
    /// Omit in JSON for legacy clips → anchor equals `startSamples` on load.
    std::optional<std::int64_t> timelineAnchorSamples;
    int laneStartFractionPermille = 0;
    int laneEndFractionPermille = 250;
    /// v12: internal PPQ domain (default 960).
    int ticksPerQuarter = 960;
    std::vector<ProjectFileExperimentalTimelineNoteV12> timelineNotes;
    /// v19+ optional: sparse MIDI CC automation points; omitted when empty.
    std::vector<ProjectFileExperimentalMidiCcPointV19> ccPoints;
    /// v24+ optional: sparse pitch-bend points; omitted when empty.
    std::vector<ProjectFileExperimentalMidiPitchBendPointV24> pitchBendPoints;
    /// v12+ optional: MIDI roll horizontal scroll (samples). Omitted when no saved roll viewport.
    std::int64_t midiRollVisibleStartSamples = 0;
    /// v12+ optional: MIDI roll zoom; absence or 0 = no per-clip roll viewport in file.
    double midiRollSamplesPerPixel = 0.0;
    /// v12+ optional: piano-roll Follow playhead. Always written on save; absent on load → **true**
    /// (Follow defaults ON; older files that omitted the field when false load as ON by design).
    bool midiRollFollowEnabled = true;
};

/// v16+: persisted `PluginDescription` identity for `instrumentKind` = `"GenericVst3"`.
/// Plugin binary state uses the shared optional `pluginStateBase64` on the experimental track row (v11+).
struct ProjectFileGenericVst3DescriptorV1
{
    juce::String name;
    juce::String descriptiveName;
    juce::String manufacturerName;
    juce::String pluginFormatName;
    juce::String category;
    juce::String fileOrIdentifier;
    int uniqueId = 0;
    int deprecatedUid = 0;
    bool isInstrument = true;
};

/// v20: persisted Primary proxy metadata for one instrument destination (steering §12.2).
/// The whole object is **optional** (absent key `proxy` ⇒ no proxy). Proxy audio itself is never
/// embedded in JSON (PI-024): this is metadata plus a project-relative path only. A missing or
/// malformed object never fails project load — the reader degrades it to "no proxy" (PI-025).
struct ProjectFileProxyMetadataV20
{
    /// Content-addressed generation identity == the canonical fingerprint hash of the published
    /// render ("sha256:…"). Empty ⇒ invalid ⇒ whole object treated as absent on load.
    juce::String generationId;
    int fingerprintSchemaVersion = 1;
    /// Fingerprint hash algorithm id (1 = SHA-256, `proxy_fingerprint::kFingerprintAlgorithmId`).
    /// Optional v20 key (P1D preflight); absent loads as 1.
    int fingerprintAlgorithmId = 1;
    /// Project-relative path under `InstrumentProxies/` (forward slashes). Empty ⇒ invalid.
    juce::String relativePath;
    /// Recorded RENDER sample rate — generation identity (PI-030). Playback at another engine
    /// rate adapts (derived representation); the mismatch never invalidates the generation.
    double sampleRate = 0.0;
    /// Asset length at the recorded render rate. The asset ends when the accepted tail completes
    /// (§15.6) — it is never zero-padded to the project end.
    std::int64_t lengthSamples = 0;
    /// Rendered audio channel count (proxy v1 assets are stereo, §15.5). Optional v20 key
    /// (P1D preflight); absent loads as 2. The concrete sample format is versioned by
    /// `proxyFormatVersion` (format v1 = 32-bit-float WAV).
    int channels = 2;
    /// PI-014: `getLatencySamples` of the prepared render instance; recorded, never pre-trimmed.
    int pluginLatencySamples = 0;
    int latencyPolicyVersion = 1;
    int tailPolicyVersion = 1;
    int renderPolicyVersion = 1;
    int proxyFormatVersion = 1;
    /// ISO-8601 UTC render timestamp (informational only; never part of validity identity).
    juce::String renderedUtc;
    /// P1F optional (§15.7): explicit silent generation — a valid published generation with NO
    /// audio asset (empty `relativePath`, `lengthSamples` 0). Playback of a silent generation is
    /// silence by definition. Absent loads as false; a silent generation is valid only with an
    /// empty path (no ambiguous fake paths), a non-silent one only with a non-empty path.
    bool silentGeneration = false;

    // ------------------------------------------------------------------ P1G
    // Recorded identity inputs of the published generation (steering §12.3):
    // currency is evaluated by recomputing the expected fingerprint UNDER THE
    // GENERATION'S RECORDED RENDER CONFIGURATION — these fields make that
    // recomputation possible when the Primary plugin is not loaded (the
    // portable case, PI-030). All keys are optional/additive; absent values
    // load as the defaults below. When `pluginFileOrIdentifier` is empty the
    // recorded identity is unknown (pre-P1G metadata) and missing-Primary
    // currency conservatively evaluates to Stale.
    /// F1 identity inputs exactly as hashed at render time.
    juce::String pluginFileOrIdentifier;
    int pluginUniqueId = 0;
    int pluginDeprecatedUid = 0;
    juce::String pluginFormatName;
    bool pluginIsInstrument = true;
    juce::String pluginVersionAtRender;
    /// F2 state-identity component recorded at publication (§9.4.2). Never a blob hash.
    std::int64_t primaryStateRevisionAtPublish = 0;
    bool pairedWithSavedStateAtRender = false;
    /// Save pairing stamp: the destination host's live semantic revision at the moment this
    /// metadata was last SAVED with a loaded Primary. Pairing holds when it equals
    /// `primaryStateRevisionAtPublish` — the saved plugin state blob is then by construction
    /// the state this generation rendered (§12.3 "persisted save-pairing"). 0 = never stamped.
    std::int64_t primaryStateRevisionAtSave = 0;
    /// F10/F11 render-config inputs as recorded (0/defaults = unknown → fall back to
    /// the current session/policy constants).
    double timelineReferenceRate = 0.0;
    int renderBlockSize = 512;
    int noteOffGateMs = 100;
};

/// v11: experimental Groove Agent instrument row + in-memory MIDI clips (advisory `pluginBundlePath` only).
/// Optional `pluginStateBase64`: Base64 `AudioPluginInstance::getStateInformation` when saved with plug-in loaded.
struct ProjectFileExperimentalInstrumentTrackV1
{
    /// v13+: binding row in `tracks[]`; 0 before migration / legacy payloads.
    TrackId trackId = kInvalidTrackId;
    bool enabled = true;
    juce::String name { "Groove Agent SE" };
    juce::String instrumentKind { "GrooveAgentSE" };
    juce::String requiredKitName { "FiftySixDegreesModified" };
    /// Local hint only; may be missing on another machine (path repair may still find the plugin).
    juce::String pluginBundlePath;
    /// Optional Base64 blob from `AudioPluginInstance::getStateInformation` when saved with plugin loaded.
    juce::String pluginStateBase64;
    bool pluginWasLoadedOnSave = false;
    bool powerOn = true;
    bool muted = false;
    /// v12+ optional: manual drum-row labels (JSON `"drumNoteNames"`); user overrides keyed by MIDI note (0–127).
    /// Omitted when empty.
    std::vector<std::pair<int, juce::String>> drumNoteNameOverrides;
    /// v12+ optional: persisted `autoPlugin` kit names (JSON `"drumNoteNamesAutoPlugin"`). Omitted when empty / absent on load.
    std::vector<std::pair<int, juce::String>> drumNoteNameAutoPlugin;
    std::vector<ProjectFileExperimentalInstrumentClipV1> clips;
    /// v16+: present when JSON carries `genericVst3Descriptor` for catalog instrument restore.
    bool hasGenericVst3Descriptor = false;
    ProjectFileGenericVst3DescriptorV1 genericVst3Descriptor;
    /// v20+ optional (`pluginVersion`): `PluginDescription::version` captured at save while the
    /// plugin was loaded (fingerprint input F1v, steering §9.3). Empty = unknown/absent — older
    /// files and saves without a loaded plugin carry no version. Same-version-different-binary
    /// upgrades are accepted as undetectable in v1 (documented limitation).
    juce::String pluginVersion;
    /// v20+ optional (`proxy` object): present only when `hasProxy`. Absent/malformed ⇒ no proxy.
    bool hasProxy = false;
    ProjectFileProxyMetadataV20 proxy;
    /// v20+ optional (`proxyUpdateMode`): "auto" | "onSave" | "manual" | "off" (steering §18.1).
    /// Absent or unrecognized loads as "manual"; the key is always written, "auto" included.
    juce::String proxyUpdateMode { "manual" };
    /// v21+ optional (`secondary` object, P2 — steering §17, PID-008/PID-009): the OPTIONAL
    /// locally-available Secondary working instrument for machines where the Primary cannot
    /// load. Stored completely separately from the Primary identity/state fields above and from
    /// the proxy metadata — Secondary configuration is NEVER a proxy-fingerprint input and never
    /// repurposes a Primary field. Absent object ⇒ no Secondary assigned (the default; DAL never
    /// auto-chooses one). The whole object round-trips even when the Secondary plugin cannot be
    /// loaded on the current machine.
    bool hasSecondary = false;
    ProjectFileGenericVst3DescriptorV1 secondaryDescriptor;
    /// Local bundle-path hint for the Secondary (advisory; catalog resolution may still find it).
    juce::String secondaryPluginBundlePath;
    /// Base64 `getStateInformation` blob of the Secondary instance (independent of the Primary blob).
    juce::String secondaryPluginStateBase64;
    /// Secondary MIDI delivery mapping: 0 = Preserve channels (default); 1..16 = force every
    /// Secondary-delivered channel message to that channel. Applied ONLY to Secondary delivery —
    /// stored notes, Primary channel settings, and MIDI export are never rewritten.
    int secondaryForcedMidiChannel = 0;
};

/// v26 save-path handoff from the arrangement UI (the owner of row heights) into
/// `Session::saveProjectToFile`: the last chosen preset key plus every row's actual height in px.
/// Not a JSON shape of its own — the writer stores the preset at the root (`trackRowHeightPreset`)
/// and each height on its track (`tracks[].rowHeight`), the single storage model for row heights.
struct ProjectFileTrackRowHeightsV1
{
    /// "small" | "medium" | "large" (`track_row_heights::persistenceKeyForPreset`).
    juce::String presetKey;
    /// Session-ordered `{TrackId, effective height px}` for EVERY row.
    std::vector<std::pair<TrackId, int>> perTrackRowHeightPx;
};

/// v27: one persisted visual track group (root `visualTrackGroups[]`): purely visual collapsible
/// grouping of adjacent arrangement tracks (see `domain/VisualTrackGroup.h`). Stores identity
/// (name), membership (stable `TrackId`s in session order), and the collapsed display state —
/// NEVER member row heights (collapse must not overwrite a track's normal height). `Session`
/// validates on load: unknown member ids are dropped, and a group that ends up with <2 members,
/// overlaps another group, or is non-contiguous is ignored (members render as normal tracks).
struct ProjectFileVisualTrackGroupV1
{
    juce::String name;
    bool collapsed = false;
    std::vector<TrackId> memberTrackIds;
};

/// Optional main application window placement (root `mainWindow` object); omitted in older projects.
/// Values are **screen** coordinates in pixels (same as `DocumentWindow::getScreenBounds()`).
struct ProjectFileMainWindowBoundsV1
{
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    /// Optional `maximized` JSON property (absent in older files → false). When true, the saved
    /// x/y/w/h are the maximized bounds; restore applies bounds first, then re-maximizes.
    bool maximized = false;
    /// Optional `followPlayhead` JSON property, only used on the root `mainWindow` object (the
    /// MIDI editor persists its Follow per clip). Absent in older files → **true** (Follow ON).
    bool followPlayhead = true;
};

/// Optional mixer window (root `mixerWindow`); omitted in older projects. The saved project is
/// the mixer mode that reopens with the file. Machine-local `ui-layout.xml` is only the fallback
/// when this object is absent. Section keys match `mixer_layout::sectionKey`.
struct ProjectFileMixerWindowV1
{
    bool open = false;
    bool hasBounds = false;
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    /// Present keys only. A missing key keeps the mixer's default for that section.
    std::vector<std::pair<juce::String, bool>> sections;
    std::vector<std::pair<juce::String, int>> sectionHeights;
};

/// Optional MIDI editor workspace (root `midiEditorWorkspace`); omitted in older projects and when
/// the editor was closed at save. Window bounds live separately in `midiEditorWindow`. Horizontal
/// roll scroll/zoom/Follow are per-clip (`midiRoll*` clip fields), not duplicated here.
struct ProjectFileMidiEditorWorkspaceV1
{
    /// True when the MIDI editor window was open (visible) at save; load may auto-reopen it.
    bool open = false;
    /// Timeline instrument track the editor was bound to (0 = unknown).
    juce::int64 instrumentTrackId = 0;
    /// Bound `InstrumentMidiClip` id (0 = unknown/scratch).
    juce::int64 clipId = 0;
    /// Vertical pitch scroll: topmost visible MIDI pitch at the grid (-1 = absent).
    int topVisibleMidiPitch = -1;
    /// Velocity lane height in px; 0 = minimized, -1 = absent (use default).
    int velocityLaneHeight = -1;
    /// Row label mode: 1 = piano, 2 = drum names, 0 = absent (auto from kit).
    int rowLabelMode = 0;
    /// Keep on top: the editor stays in front of DAL's main window (window order only). Optional
    /// `keepOnTop` key, written only when true; absent (older files, older groups) = off. Kept even
    /// when the editor is closed (`open` false), so it returns when the editor is opened later.
    bool keepOnTop = false;
};

/// One saved window placement group (root `windowPlacementGroups[]`). The project owns its groups;
/// the machine-local `ui-layout.xml` remembers only the preferred group NUMBER. Each window part is
/// optional: an absent part leaves that window as it is when the group is restored. Coordinates
/// are logical screen pixels, the same as the legacy root window objects, stored UNCLAMPED (a
/// restore fits them to the screens present without changing the stored values).
struct ProjectFileWindowPlacementGroupV1
{
    /// Stable positive number (1, 2, 3 ...). Never renumbered; a new group gets max + 1.
    int number = 1;
    /// Optional display name ("Niclas", "Conny"); empty = none.
    juce::String name;
    bool hasMainWindow = false;
    ProjectFileMainWindowBoundsV1 mainWindow;
    /// Mixer visibility and bounds only (section flags / heights stay in the root `mixerWindow`).
    bool hasMixer = false;
    bool mixerOpen = false;
    bool mixerHasBounds = false;
    int mixerX = 0;
    int mixerY = 0;
    int mixerWidth = 0;
    int mixerHeight = 0;
    bool hasMidiEditorWindow = false;
    ProjectFileMainWindowBoundsV1 midiEditorWindow;
    /// Editor visibility + bound event (stable track / clip ids, never pointers) + view.
    bool hasMidiEditorWorkspace = false;
    ProjectFileMidiEditorWorkspaceV1 midiEditorWorkspace;
};

/// Optional Audio Mixdown UI settings (root `audioMixdown`); omitted in older projects.
struct ProjectFileAudioMixdownV1
{
    juce::String fileNameWithoutExtension;
    /// Relative path under project folder (forward slashes), e.g. `"Mixdown"`, or an absolute OS path.
    juce::String outputDirectory;
    /// `"wave"` (default) or `"mpeg1Layer3"`.
    juce::String fileType;
    /// 16 / 24 / 32, or **0** when absent or invalid in JSON.
    int wavBitDepth = 0;
    int mp3BitRateKbps = 320;
};

// Minimal project snapshot: multi-track, placed clips, monotonic id seeds, transport hints.
struct ProjectFileV1
{
    /// Solo memories persisted per project (root `soloMemories`): exactly four slots.
    static constexpr int kSoloMemoryCount = 4;

    /// Current JSON writer version (**31** adds the optional per-clip `eventGainDb`,
    /// `fadeInSamples` and `fadeOutSamples` on each placed audio clip. Omitted at 0 dB / no
    /// fade; absent keys load as 0 dB and no fades. Versions **29** and **30** are reserved
    /// for the unmerged Volume/Pan automation branch and are rejected, not interpreted.)
    /// (**28** adds the optional per-track `tracks[].colour` palette
    /// key — `"blue" | "teal" | "green" | "ochre" | "orange" | "red" | "purple"`, omitted for the
    /// default grey — and extends the root `trackRowHeightPreset` vocabulary with `"micro"` and
    /// `"mini"`; row heights now live on the Micro + n x 14 px grid (`ui/TrackRowHeightPresets.h`),
    /// saved heights are clamped but never re-snapped on load. Absent keys (every pre-v28 file)
    /// load as default grey / the historical Medium; UI metadata only.)
    /// (**27** adds the optional root `visualTrackGroups` — an array
    /// of purely visual collapsible track groups, each `{ name, collapsed, memberTrackIds[] }`.
    /// Omitted when no group exists; absent key (every pre-v27 file) loads as no groups. Layout
    /// metadata only: tracks, clips, routing, Solo and row heights are untouched.)
    /// (**26** adds the optional root `trackRowHeightPreset` — the
    /// last explicitly chosen shared track-height preset, `"small" | "medium" | "large"` — and the
    /// optional per-track `tracks[].rowHeight` actual arrangement row height in logical px. Both
    /// additive with absent-key defaults: pre-v26 files load with preset = Medium and every row at
    /// the preset default, exactly their historical look. UI-only fields: clip times, routing,
    /// Solo memories and musical data are untouched.)
    /// (**25** adds the optional root `soloMemories` — an array of
    /// exactly four arrays of explicit soloed `TrackId`s (Solo memory 1 … 4). Omitted when all four
    /// memories are empty; absent key (every pre-v25 file) loads as four empty memories. Only the
    /// stored memory **content** is persisted — the temporary solo set, the active memory
    /// selection, and every derived solo/mute state are deliberately NOT part of the file.)
    /// (**24** adds the optional `tracks[].midiInput` /
    /// `midiInputDeviceId` / `midiInputDeviceName` / `midiInputChannel` — per Instrument/Midi-row
    /// live MIDI input for monitoring and recording; absent = None — and the optional
    /// `experimentalInstrumentTracks[].clips[].pitchBend` sparse 14-bit pitch-bend points; both
    /// additive with absent-key defaults).
    /// **23** adds the optional `tracks[].inputKind` /
    /// `inputChanA` / `inputChanB` — per-audio-track device input assignment for recording and
    /// input monitoring; additive with absent-key default = first active input, mono — the
    /// pre-v23 capture behavior).
    /// **22** adds the optional `tracks[].preGainDb` — per-audio-track
    /// pre-gain in dB before inserts/fader; additive with absent-key default 0.0 = unity).
    /// **21** adds the optional
    /// `experimentalInstrumentTracks[].secondary` object — P2 Secondary instrument; additive with
    /// absent-key defaults, never touching Primary fields).
    /// **20** adds the root `timelineSampleRate` timeline reference
    /// rate — TLD-1, steering §10.1 — plus `experimentalInstrumentTracks[].pluginVersion`,
    /// optional `.proxy` metadata, and `.proxyUpdateMode`; all additive with absent-key defaults).
    /// **19** adds `experimentalInstrumentTracks[].clips[].ccPoints`
    /// — sparse MIDI CC automation. **18** adds `tracks[].kind == "midi"` rows with `midiTo`.
    /// **17** adds `tracks[].midiChannel`. **16** adds `experimentalInstrumentTracks[].genericVst3Descriptor`.
    /// **15** adds `tracks[].sends[]`.
    /// **32** adds optional `tracks[].inserts[].active` (default true) and `bypassed` (default
    /// false): the host's own insert Active and Bypass, not the plug-in's VST3 bypass parameter.
    /// Absent keys keep the previous sound (processing on, host bypass off).
    static constexpr int kCurrentVersion = 32;

    int version = kCurrentVersion;
    PlacedClipId nextPlacedClipId = 1;
    TrackId nextTrackId = 2;
    TrackId activeTrackId = 1;
    std::int64_t playheadSamples = 0;
    double deviceSampleRateAtSave = 0.0;
    /// v20: the **timeline reference sample rate** (TLD-1, steering §10.1): the rate under which
    /// every persisted sample-domain timeline field (clip placements, MIDI clip anchors/windows,
    /// locators, arrangement extent, playhead) is interpreted. Separate coordinate domain from the
    /// live audio-device rate: a device-rate change MUST NOT re-stamp this field and MUST NOT
    /// reinterpret the stored integers. The reader always normalizes this field to a valid rate:
    /// v19-and-older files (and malformed values) initialize it from `deviceSampleRateAtSave`
    /// (best available historical reference; 48000 when that is also invalid). Note the Locked
    /// honesty limitation: migration cannot reconstruct timing a historical v19 re-save at a
    /// different device rate already destroyed — v20 pins the interpretation from migration on.
    double timelineSampleRate = 0.0;
    // v3: effective arrangement extent in samples (optional in JSON; 0 = treat as “absent / floor
    // from content only” on load — see `SessionSnapshot::withTracks`).
    std::int64_t arrangementExtentSamples = 0;
    // v6: timeline locators (samples). Omitted in JSON when 0; `right == 0` = right locator unset.
    std::int64_t leftLocatorSamples = 0;
    std::int64_t rightLocatorSamples = 0;
    // v10: cycle/loop armed (Transport). Omitted in JSON when false (default).
    bool cycleEnabled = false;
    /// Optional root (Slice A): global musical metadata; absent in older files → struct defaults.
    double bpm = 120.0;
    int timeSignatureNumerator = 4;
    int timeSignatureDenominator = 4;
    int ticksPerQuarter = 960;
    /// Optional root (Slice C): arrangement snap UI; absent in older files → defaults below.
    bool snapEnabled = false;
    juce::String snapResolution { "1_4" };
    /// Optional root `mainWindow` object; absent in older files → do not restore window geometry.
    bool hasMainWindowBounds = false;
    ProjectFileMainWindowBoundsV1 mainWindowBounds;
    /// Optional root `midiEditorWindow` object; same shape/coordinates as `mainWindow`. Absent in
    /// older files → MIDI editor opens with its default centred size. Never auto-opens the editor.
    bool hasMidiEditorWindowBounds = false;
    ProjectFileMainWindowBoundsV1 midiEditorWindowBounds;
    /// Optional root `midiEditorWorkspace` object; absent in older files → no auto-reopen.
    bool hasMidiEditorWorkspace = false;
    ProjectFileMidiEditorWorkspaceV1 midiEditorWorkspace;
    /// Optional root `mixerWindow` object; absent in older files → machine-local layout, mixer hidden.
    bool hasMixerWindow = false;
    ProjectFileMixerWindowV1 mixerWindow;
    /// Optional root `windowPlacementGroups` (omitted when empty; older files have none). Sorted
    /// by number, numbers unique and positive on read. The legacy root window objects above are
    /// still written (the active group's placement) so older DAL versions keep opening the layout.
    std::vector<ProjectFileWindowPlacementGroupV1> windowPlacementGroups;
    /// v25: four persisted Solo memories (explicit `TrackId` sets). Index 0 = memory "1". Entries
    /// are deduplicated and validated against `tracks` on load by `Session` (unknown ids dropped
    /// silently — never a crash, never a false-active solo).
    std::array<std::vector<TrackId>, kSoloMemoryCount> soloMemories;
    /// v26: last explicitly chosen shared track-height preset (root `trackRowHeightPreset`,
    /// `"small" | "medium" | "large"`). Empty = absent (every pre-v26 file) → Medium on load; any
    /// unknown value also repairs to Medium. Default height for new tracks; the dropdown's status
    /// is derived from the actual heights, not from this key.
    juce::String trackRowHeightPreset;
    /// v27: persisted visual track groups (root `visualTrackGroups`, omitted when empty). Already
    /// filtered to displayable groups on save; re-validated against `tracks` on load by `Session`.
    std::vector<ProjectFileVisualTrackGroupV1> visualTrackGroups;
    std::vector<ProjectFileTrackV1> tracks;
    // v11+: optional; omitted in older files — empty after read.
    std::vector<ProjectFileExperimentalInstrumentTrackV1> experimentalInstrumentTracks;
    /// Present when JSON root contains optional `audioMixdown` object (any version).
    bool hasAudioMixdown = false;
    ProjectFileAudioMixdownV1 audioMixdown;
};

[[nodiscard]] juce::Result writeProjectFile(const juce::File& file, const ProjectFileV1& data);
[[nodiscard]] juce::Result readProjectFile(const juce::File& file, ProjectFileV1& outData);

// --- Musical undo (I3i): same DTO shape as project save, but never carries plugin state ----------
void stripExperimentalInstrumentTrackPluginFieldsForUndo(ProjectFileExperimentalInstrumentTrackV1& t) noexcept;
[[nodiscard]] bool experimentalInstrumentTracksMusicalUndoEqual(
    const std::vector<ProjectFileExperimentalInstrumentTrackV1>& a,
    const std::vector<ProjectFileExperimentalInstrumentTrackV1>& b) noexcept;

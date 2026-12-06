cmake_minimum_required(VERSION 3.22)

project(MiniDAWLab VERSION 1.4.6 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(FetchContent)

# Non-owning IEditController* / IUnitInfo* on ExtensionsVisitor::VST3Client (see cmake/patches). Checkout first so
# `git apply` stays idempotent if those files were already patched in the FetchContent working tree.
FetchContent_Declare(
    JUCE
    GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
    GIT_TAG 8.0.4
    PATCH_COMMAND git checkout HEAD --
        modules/juce_audio_processors/utilities/juce_ExtensionsVisitor.h
        modules/juce_audio_processors/format_types/juce_VST3PluginFormat.cpp
        && git apply --ignore-whitespace
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/patches/juce-8.0.4-vst3-extensions-visitor.patch"
    UPDATE_DISCONNECTED 1
)
FetchContent_MakeAvailable(JUCE)

juce_add_gui_app(MiniDAWLab
    PRODUCT_NAME "MiniDAWLab"
    VERSION ${PROJECT_VERSION}
    COMPANY_NAME "MiniDAWLab"
)

juce_add_binary_data(MiniDAWLabToolStripIcons
    HEADER_NAME MiniDAWLabToolStripBinaryData.h
    NAMESPACE mini_daw_tool_strip_icons
    SOURCES
        assets/ui/tools/pointer_tool.png
        assets/ui/tools/split_tool.png)

juce_generate_juce_header(MiniDAWLab)

target_include_directories(MiniDAWLab PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

target_sources(MiniDAWLab PRIVATE
    src/app/MainAppWindow.cpp
    src/app/ProjectMainWindowBounds.cpp
    src/app/WindowPlacementGroups.cpp
    src/app/WindowPlacementGroupsCoordinator.cpp
    src/app/InsertSilenceCommand.cpp
    src/ui/InsertSilenceDialog.cpp
    src/app/AddInstrumentTrackCoordinator.cpp
    src/app/ArrangementEventSelectionCoordinator.cpp
    src/app/MainAppDialogs.cpp
    src/app/MainMenuModel.cpp
    src/app/MainWindow.cpp
    src/app/ClipPasteboardController.cpp
    src/app/ArrangementEventMerge.cpp
    src/app/ArrangementMergeCoordinator.cpp
    src/app/SoloCoordinator.cpp
    src/app/UndoRedoCoordinator.cpp
    src/app/AudioClipImportCoordinator.cpp
    src/app/InstrumentMidiImportCoordinator.cpp
    src/app/MidiEditorPresenter.cpp
    src/app/PluginHostUiBindings.cpp
    src/app/InstrumentMusicalUndoSnapshot.cpp
    src/app/InstrumentRuntimeCoordinator.cpp
    src/app/InstrumentTimelineRowCoordinator.cpp
    src/app/ProjectIoCoordinator.cpp
    src/app/RecordingCoordinator.cpp
    src/app/LiveMidiInputCoordinator.cpp
    src/engine/LiveMidiInputBus.cpp
    src/app/TrackLanesEditCoordinator.cpp
    src/app/TrackPowerCoordinator.cpp
    src/app/TransportLayoutHelper.cpp
    src/app/TransportPlayPauseStopController.cpp
    src/app/Vst3PluginPickerCoordinator.cpp
    src/MiniDAWLabApplication.cpp
    src/diagnostics/ExperimentalPlaybackRoutingLog.cpp
    src/instruments/InstrumentTrackController.cpp
    src/plugins/ExperimentalInstrumentHost.cpp
    src/plugins/PluginInsertHost.cpp
    src/plugins/isolation/IsolatedInsertHosting.cpp
    src/plugins/isolation/IsolatedHostWorker.cpp
    src/plugins/PluginDiscovery.cpp
    src/plugins/InstrumentCatalog.cpp
    src/plugins/Vst3ChildProcessScan.cpp
    src/plugins/PluginEditorWindows.cpp
    src/audio/AudioDeviceInfo.cpp
    src/audio/LatencySettingsStore.cpp
    src/Main.cpp
    src/transport/Transport.cpp
    src/domain/AudioClip.cpp
    src/domain/AudioMixdownProjectSettings.cpp
    src/domain/PlacedClip.cpp
    src/domain/Track.cpp
    src/domain/Session.cpp
    src/domain/SessionHistory.cpp
    src/diagnostics/UndoDiagnosticFileLog.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/diagnostics/PlaybackUiLoadLog.cpp
    src/diagnostics/StabilityDiagnosticLog.cpp
    src/diagnostics/CrashDumpHandler.cpp
    src/diagnostics/StabilityScenarioRunner.cpp
    src/diagnostics/StabilityScenarioRunnerLoadAndDuplicate.cpp
    # SPIKE-01 (P0/P1A validation spike; removable): hidden --spike01-state-capture panel.
    src/diagnostics/Spike01StateCapturePanel.cpp
    src/diagnostics/StabilityInvariants.cpp
    src/diagnostics/DrumNameDiagnosticFileLog.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/SessionRouting.cpp
    src/io/AudioFileLoader.cpp
    src/io/MonoWavFileWriter.cpp
    src/io/AudioWaveformCache.cpp
    src/io/ProjectFile.cpp
    src/io/ProjectAudioImport.cpp
    src/io/InstrumentMidiClipExport.cpp
    src/engine/CountInClickOutput.cpp
    src/playback/ExperimentalInstrumentPlaybackBridge.cpp
    src/engine/PlaybackMixHelpers.cpp
    src/engine/SoloMuteView.cpp
    src/engine/RoutingPlanBuilder.cpp
    src/engine/PlaybackEngine.cpp
    src/engine/ReadAheadRenderer.cpp
    src/engine/ReadAheadStartupConfig.cpp
    src/engine/InstrumentRenderPool.cpp
    src/app/AudioMixdownExporter.cpp
    src/app/AudioMixdownProgressWindow.cpp
    src/app/Mp3LameEncoder.cpp
    src/app/AudioMixdownDialog.cpp
    src/engine/RecorderService.cpp
    src/ui/ClipWaveformView.cpp
    src/ui/EditToolIconStrip.cpp
    src/ui/ToolStripIconImages.cpp
    src/ui/PlayheadOverlay.cpp
    src/ui/UiPlayheadClock.cpp
    src/ui/ForbiddenCursor.cpp
    src/ui/TimelineRulerView.cpp
    src/ui/TimelineLocatorPainter.cpp
    src/ui/LatencySettingsView.cpp
    src/ui/ReadAheadPreferenceSection.cpp
    src/ui/CollapsibleSideStrip.cpp
    src/ui/InspectorPanControl.cpp
    src/ui/InspectorView.cpp
    src/ui/InspectorPanel.cpp
    src/ui/ChannelStripPanel.cpp
    src/ui/ChannelFaderComponent.cpp
    src/ui/LevelMeterComponent.cpp
    src/ui/LevelMeterHub.cpp
    src/ui/mixer/MixerChannelStrip.cpp
    src/ui/mixer/MixerContentComponent.cpp
    src/ui/mixer/MixerWindow.cpp
    src/ui/InstrumentAlternativesPopup.cpp
    src/ui/TimelineViewportModel.cpp
    src/ui/TrackLanesView.cpp
    src/ui/TrackHeaderView.cpp
    src/ui/UiLayoutSettingsStore.cpp
    src/ui/experimental/ExperimentalMidiPatternPlayer.cpp
    src/ui/experimental/ExperimentalMidiPatternPlayerHostBinding.cpp
    src/ui/experimental/ExperimentalMidiImport.cpp
    src/ui/experimental/ExperimentalPianoRollView.cpp
    src/ui/experimental/ExperimentalPianoRollCohort.cpp
    src/ui/experimental/ExperimentalMidiEditorWindow.cpp
    src/ui/WindowOwnership.cpp
)

target_compile_definitions(MiniDAWLab
    PRIVATE
        JUCE_WEB_BROWSER=0
        JUCE_USE_CURL=0
        JUCE_PLUGINHOST_VST3=1
        JUCE_APPLICATION_NAME_STRING="$<TARGET_PROPERTY:MiniDAWLab,JUCE_PRODUCT_NAME>"
        JUCE_APPLICATION_VERSION_STRING="$<TARGET_PROPERTY:MiniDAWLab,JUCE_VERSION>"
)

# -----------------------------------------------------------------------------
# Native ASIO backend (Windows). JUCE's ASIO device type needs the Steinberg ASIO SDK headers
# (iasiodrv.h et al). The SDK's license does not allow redistributing it in this repository, so
# it is expected locally at external_tools/asiosdk/ (gitignored) — see the README.txt there for
# the download link. When the headers are absent the app still builds, just without the ASIO
# entry in the audio-settings backend list (WASAPI/DirectSound remain). Only SDK *headers* are
# used; the actual device drivers (RME/Behringer/…) are the user's own installed drivers and
# are never bundled.
set(MINIDAW_ASIO_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external_tools/asiosdk"
    CACHE PATH "Directory holding the Steinberg ASIO SDK (must contain common/iasiodrv.h)")
if (WIN32 AND EXISTS "${MINIDAW_ASIO_SDK_DIR}/common/iasiodrv.h")
    target_compile_definitions(MiniDAWLab PRIVATE JUCE_ASIO=1)
    target_include_directories(MiniDAWLab PRIVATE "${MINIDAW_ASIO_SDK_DIR}/common")
    message(STATUS "MiniDAWLab: ASIO backend ENABLED (SDK: ${MINIDAW_ASIO_SDK_DIR})")
elseif (WIN32)
    message(STATUS "MiniDAWLab: ASIO backend DISABLED — Steinberg ASIO SDK not found at "
                   "${MINIDAW_ASIO_SDK_DIR}/common/iasiodrv.h (see external_tools/asiosdk/README.txt)")
endif()

target_link_libraries(MiniDAWLab
    PRIVATE
        MiniDAWLabToolStripIcons
        juce::juce_audio_devices
        juce::juce_audio_utils
        juce::juce_audio_processors
        juce::juce_audio_formats
        juce::juce_gui_extra
        juce::juce_cryptography
        juce::juce_recommended_config_flags
        juce::juce_recommended_lto_flags
        juce::juce_recommended_warning_flags
)

# -----------------------------------------------------------------------------
# MiniDAWSelftests (Phase B.1): deterministic Level-1 unit tests for the pure MIDI-editor logic
# headers (audition timing with a fake clock, title/status wording, octave labels, channel
# semantics). Console app; no audio device, no UI, no VST3. Run the exe: exit 0 = all green.
# -----------------------------------------------------------------------------
juce_add_console_app(MiniDAWSelftests PRODUCT_NAME "MiniDAWSelftests")
target_sources(MiniDAWSelftests PRIVATE
    tests/selftest/MiniDAWSelftestsMain.cpp
    src/io/InstrumentMidiClipExport.cpp
    src/io/ProjectFile.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/ui/experimental/ExperimentalMidiPatternPlayer.cpp
    # P1C (Portable Instruments): domain track/snapshot sources so the deterministic MIDI
    # dependency / proxy fingerprint tests run against the real SessionSnapshot, not mocks.
    src/domain/Track.cpp
    src/domain/PlacedClip.cpp
    src/domain/AudioClip.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/SessionRouting.cpp)
target_include_directories(MiniDAWSelftests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(MiniDAWSelftests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(MiniDAWSelftests
    PRIVATE
        juce::juce_audio_basics
        # P1D: temporary-WAV write/validate in the ProxyRenderExecutor.h tests.
        juce::juce_audio_formats
        # P1C: proxy fingerprint hashing (juce::SHA256) in ProxyFingerprint.h tests.
        juce::juce_cryptography
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)

# -----------------------------------------------------------------------------
# InputRoutingFocusedTests (input-selection/monitoring slice): focused deterministic tests for
# per-track input selection + software input monitoring — production mapping/domain/persistence/
# recorder/mix-helper code, injected-input fixtures, no audio device, no UI, no VST3 hosting
# (PlaybackMixHelpers' plugin-host entry points are satisfied by never-executed link stubs in the
# test main). Run the exe: exit 0 = all green.
# -----------------------------------------------------------------------------
juce_add_console_app(InputRoutingFocusedTests PRODUCT_NAME "InputRoutingFocusedTests")
target_sources(InputRoutingFocusedTests PRIVATE
    tests/selftest/InputRoutingFocusedTestsMain.cpp
    src/domain/Track.cpp
    src/domain/PlacedClip.cpp
    src/domain/AudioClip.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/SessionRouting.cpp
    src/engine/PlaybackMixHelpers.cpp
    src/engine/SoloMuteView.cpp
    src/engine/RecorderService.cpp
    src/io/MonoWavFileWriter.cpp
    src/io/ProjectFile.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    # Monitor-button UI render checks (offscreen snapshots of the production header paint path).
    src/ui/TrackHeaderView.cpp
    src/ui/ForbiddenCursor.cpp)
target_include_directories(InputRoutingFocusedTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(InputRoutingFocusedTests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
    JUCE_PLUGINHOST_VST3=0 JUCE_MODAL_LOOPS_PERMITTED=1)
target_link_libraries(InputRoutingFocusedTests
    PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_formats
        # PluginInsertHost.h / ExperimentalInstrumentHost.h compile-time deps (stubs at link).
        juce::juce_audio_processors
        juce::juce_gui_basics
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)

# -----------------------------------------------------------------------------
# TrackDuplicateFocusedTests (1.1.19 Duplicate Track): the domain step `SessionSnapshot::
# withTrackDuplicated` + `PlacedClip::withId` — position, name, new clip ids with shared material,
# strip settings / routing / sends / MIDI To copied, refusals (Stereo Out, unknown / taken / invalid
# id), Master invariant. No device, no UI, no plug-ins. Run the exe: exit 0 = all green.
# -----------------------------------------------------------------------------
juce_add_console_app(TrackDuplicateFocusedTests PRODUCT_NAME "TrackDuplicateFocusedTests")
target_sources(TrackDuplicateFocusedTests PRIVATE
    tests/selftest/TrackDuplicateFocusedTestsMain.cpp
    src/domain/Track.cpp
    src/domain/PlacedClip.cpp
    src/domain/AudioClip.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/SessionRouting.cpp)
target_include_directories(TrackDuplicateFocusedTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(TrackDuplicateFocusedTests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
    JUCE_PLUGINHOST_VST3=0 JUCE_MODAL_LOOPS_PERMITTED=1)
target_link_libraries(TrackDuplicateFocusedTests
    PRIVATE
        juce::juce_audio_basics
        juce::juce_core
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)

# -----------------------------------------------------------------------------
# PluginInsertTempoFocusedTests: regression coverage for the real DAL VST3 insert host's
# AudioPlayHead → JUCE VST3 ProcessContext bridge. Loads a supplied built VST3 bundle, so it
# exercises the production PluginInsertHost rather than a parallel test host or global install.
# -----------------------------------------------------------------------------
juce_add_console_app(PluginInsertTempoFocusedTests PRODUCT_NAME "PluginInsertTempoFocusedTests")
target_sources(PluginInsertTempoFocusedTests PRIVATE
    tests/selftest/PluginInsertTempoFocusedTestsMain.cpp
    src/plugins/PluginInsertHost.cpp
    src/plugins/isolation/IsolatedInsertHosting.cpp
    src/plugins/PluginEditorWindows.cpp)
target_include_directories(PluginInsertTempoFocusedTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(PluginInsertTempoFocusedTests PRIVATE
    JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_PLUGINHOST_VST3=1 JUCE_MODAL_LOOPS_PERMITTED=1)
target_link_libraries(PluginInsertTempoFocusedTests
    PRIVATE
        juce::juce_audio_processors
        juce::juce_gui_extra
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)

# -----------------------------------------------------------------------------
# MixdownPreGainFocusedTests: pre-gain through the PRODUCTION domain/session/mix-helper/VST3-insert
# code (DAL Mono Delay and optionally AmpliTube loaded through the real PluginInsertHost), the
# pre-fix LAME pipe hang reproduced and the production Mp3LameEncoder verified (decode back with
# lame --decode), and the production AudioMixdownProgressWindow captured from the SCREEN while the
# message thread is blocked, with Cancel delivered as a real OS click. Also writes the audio-only
# fixture project for `MiniDAWLab.exe --stability-pregain` (--make-fixture <dir>).
# -----------------------------------------------------------------------------
juce_add_console_app(MixdownPreGainFocusedTests PRODUCT_NAME "MixdownPreGainFocusedTests")
target_sources(MixdownPreGainFocusedTests PRIVATE
    tests/selftest/MixdownPreGainFocusedTestsMain.cpp
    src/app/AudioMixdownProgressWindow.cpp
    src/app/Mp3LameEncoder.cpp
    src/diagnostics/StabilityDiagnosticLog.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/diagnostics/UndoDiagnosticFileLog.cpp
    src/domain/Session.cpp
    src/domain/SessionHistory.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/SessionRouting.cpp
    src/domain/Track.cpp
    src/domain/PlacedClip.cpp
    src/domain/AudioClip.cpp
    src/domain/AudioMixdownProjectSettings.cpp
    src/engine/PlaybackMixHelpers.cpp
    src/engine/SoloMuteView.cpp
    src/io/AudioFileLoader.cpp
    src/io/MonoWavFileWriter.cpp
    src/io/ProjectFile.cpp
    src/plugins/PluginInsertHost.cpp
    src/plugins/isolation/IsolatedInsertHosting.cpp
    src/plugins/PluginEditorWindows.cpp
    src/transport/Transport.cpp)
target_include_directories(MixdownPreGainFocusedTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(MixdownPreGainFocusedTests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
    JUCE_PLUGINHOST_VST3=1 JUCE_MODAL_LOOPS_PERMITTED=1)
target_link_libraries(MixdownPreGainFocusedTests
    PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_formats
        juce::juce_audio_devices
        juce::juce_audio_processors
        juce::juce_gui_extra
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)
if (MSVC)
    target_compile_options(MixdownPreGainFocusedTests PRIVATE /wd4458)
endif()

# -----------------------------------------------------------------------------
# EventEnvelopeFocusedTests: per-clip event gain and linear fades through the
# production mix helpers, playback callback, pump-mode read-ahead, offline
# mixdown, project file and the lane mouse handlers.
# -----------------------------------------------------------------------------
juce_add_console_app(EventEnvelopeFocusedTests PRODUCT_NAME "EventEnvelopeFocusedTests")
target_sources(EventEnvelopeFocusedTests PRIVATE
    tests/selftest/EventEnvelopeFocusedTestsMain.cpp
    src/instruments/InstrumentTrackController.cpp
    src/diagnostics/StabilityDiagnosticLog.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/diagnostics/UndoDiagnosticFileLog.cpp
    src/diagnostics/PlaybackUiLoadLog.cpp
    src/diagnostics/ExperimentalPlaybackRoutingLog.cpp
    src/diagnostics/DrumNameDiagnosticFileLog.cpp
    src/domain/Session.cpp
    src/domain/SessionHistory.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/SessionRouting.cpp
    src/domain/Track.cpp
    src/domain/PlacedClip.cpp
    src/domain/AudioClip.cpp
    src/domain/AudioMixdownProjectSettings.cpp
    src/engine/PlaybackEngine.cpp
    src/engine/ReadAheadRenderer.cpp
    src/engine/InstrumentRenderPool.cpp
    src/engine/PlaybackMixHelpers.cpp
    src/engine/SoloMuteView.cpp
    src/engine/RoutingPlanBuilder.cpp
    src/engine/RecorderService.cpp
    src/engine/CountInClickOutput.cpp
    src/engine/LiveMidiInputBus.cpp
    src/io/AudioFileLoader.cpp
    src/io/AudioWaveformCache.cpp
    src/io/MonoWavFileWriter.cpp
    src/io/ProjectFile.cpp
    src/plugins/ExperimentalInstrumentHost.cpp
    src/plugins/PluginInsertHost.cpp
    src/plugins/isolation/IsolatedInsertHosting.cpp
    src/plugins/PluginEditorWindows.cpp
    src/plugins/Vst3ChildProcessScan.cpp
    src/plugins/PluginDiscovery.cpp
    src/plugins/InstrumentCatalog.cpp
    src/ui/experimental/ExperimentalMidiPatternPlayer.cpp
    src/ui/ClipWaveformView.cpp
    src/ui/TimelineViewportModel.cpp
    src/ui/TimelineRulerView.cpp
    src/ui/TimelineLocatorPainter.cpp
    src/ui/UiPlayheadClock.cpp
    src/ui/ForbiddenCursor.cpp
    src/transport/Transport.cpp)
target_include_directories(EventEnvelopeFocusedTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(EventEnvelopeFocusedTests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
    JUCE_PLUGINHOST_VST3=1 JUCE_MODAL_LOOPS_PERMITTED=1 JUCE_USE_MP3AUDIOFORMAT=1)
target_link_libraries(EventEnvelopeFocusedTests
    PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_formats
        juce::juce_audio_devices
        juce::juce_audio_processors
        juce::juce_audio_utils
        juce::juce_cryptography
        juce::juce_gui_extra
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)
if (MSVC)
    target_compile_options(EventEnvelopeFocusedTests PRIVATE /wd4458)
endif()
juce_generate_juce_header(EventEnvelopeFocusedTests)

# -----------------------------------------------------------------------------
# InsertPersistenceFocusedTests: VST3 insert chains across project save / reload through the
# PRODUCTION Session save/load entry points (the same ones Save, Save As and autosave call), the
# production ProjectFile JSON and the real PluginInsertHost hosting the real DAL Mono Delay plus one
# other installed VST3 effect on Audio, Instrument, Group and Master rows. Also covers the
# "temporarily unavailable plugin" placeholder (identity + state preserved across reload + save,
# identity mismatch never applies a foreign state) and explicit removal staying removed.
# -----------------------------------------------------------------------------
juce_add_console_app(InsertPersistenceFocusedTests PRODUCT_NAME "InsertPersistenceFocusedTests")
target_sources(InsertPersistenceFocusedTests PRIVATE
    tests/selftest/InsertPersistenceFocusedTestsMain.cpp
    src/app/TrackPowerCoordinator.cpp
    src/diagnostics/StabilityDiagnosticLog.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/diagnostics/UndoDiagnosticFileLog.cpp
    src/domain/Session.cpp
    src/domain/SessionHistory.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/SessionRouting.cpp
    src/domain/Track.cpp
    src/domain/PlacedClip.cpp
    src/domain/AudioClip.cpp
    src/domain/AudioMixdownProjectSettings.cpp
    src/io/AudioFileLoader.cpp
    src/io/MonoWavFileWriter.cpp
    src/io/ProjectFile.cpp
    src/plugins/PluginInsertHost.cpp
    src/plugins/isolation/IsolatedInsertHosting.cpp
    src/plugins/PluginEditorWindows.cpp
    src/transport/Transport.cpp)
target_include_directories(InsertPersistenceFocusedTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(InsertPersistenceFocusedTests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
    JUCE_PLUGINHOST_VST3=1 JUCE_MODAL_LOOPS_PERMITTED=1)
target_link_libraries(InsertPersistenceFocusedTests
    PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_formats
        juce::juce_audio_devices
        juce::juce_audio_processors
        juce::juce_gui_extra
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)
if (MSVC)
    target_compile_options(InsertPersistenceFocusedTests PRIVATE /wd4458)
endif()

# -----------------------------------------------------------------------------
# InsertAudibleFocusedTests: host Active / Bypass mix, ramp, two-slot isolation,
# undo / duplicate / v31-v32 project keys, and the built DAL plug-ins' VST3 bypass.
# -----------------------------------------------------------------------------
juce_add_console_app(InsertAudibleFocusedTests PRODUCT_NAME "InsertAudibleFocusedTests")
target_sources(InsertAudibleFocusedTests PRIVATE
    tests/selftest/InsertAudibleFocusedTestsMain.cpp
    src/diagnostics/StabilityDiagnosticLog.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/diagnostics/UndoDiagnosticFileLog.cpp
    src/domain/Session.cpp
    src/domain/SessionHistory.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/SessionRouting.cpp
    src/domain/Track.cpp
    src/domain/PlacedClip.cpp
    src/domain/AudioClip.cpp
    src/domain/AudioMixdownProjectSettings.cpp
    src/io/AudioFileLoader.cpp
    src/io/MonoWavFileWriter.cpp
    src/io/ProjectFile.cpp
    src/plugins/PluginInsertHost.cpp
    src/plugins/isolation/IsolatedInsertHosting.cpp
    src/plugins/PluginEditorWindows.cpp
    src/transport/Transport.cpp)
target_include_directories(InsertAudibleFocusedTests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(InsertAudibleFocusedTests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
    JUCE_PLUGINHOST_VST3=1 JUCE_MODAL_LOOPS_PERMITTED=1)
target_link_libraries(InsertAudibleFocusedTests
    PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_formats
        juce::juce_audio_devices
        juce::juce_audio_processors
        juce::juce_gui_extra
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)
if (MSVC)
    target_compile_options(InsertAudibleFocusedTests PRIVATE /wd4458)
endif()

# -----------------------------------------------------------------------------
# PresetProbe: a tiny VST3 effect whose processor state is a gain parameter plus a
# side string that is not a parameter. InsertPresetFocusedTests loads the built
# bundle through the real JUCE VST3 wrapper. It is not shipped with the app.
# -----------------------------------------------------------------------------
juce_add_plugin(PresetProbe
    COMPANY_NAME "MiniDAWLab"
    BUNDLE_ID "com.minidawlab.presetprobe"
    IS_SYNTH FALSE
    NEEDS_MIDI_INPUT FALSE
    NEEDS_MIDI_OUTPUT FALSE
    IS_MIDI_EFFECT FALSE
    EDITOR_WANTS_KEYBOARD_FOCUS FALSE
    COPY_PLUGIN_AFTER_BUILD FALSE
    PLUGIN_MANUFACTURER_CODE Dalb
    PLUGIN_CODE Prb1
    FORMATS VST3
    PRODUCT_NAME "PresetProbe")
target_sources(PresetProbe PRIVATE tests/fixtures/PresetProbe/PresetProbeProcessor.cpp)
target_compile_definitions(PresetProbe PUBLIC
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_VST3_CAN_REPLACE_VST2=0)
target_link_libraries(PresetProbe
    PRIVATE
        juce::juce_audio_utils
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags)

# -----------------------------------------------------------------------------
# InsertPresetFocusedTests: .vstpreset container checks, host Load/Save policy on a
# stand-in (not the JUCE wrapper), and --probe-vst3 against the real wrapper.
# -----------------------------------------------------------------------------
juce_add_console_app(InsertPresetFocusedTests PRODUCT_NAME "InsertPresetFocusedTests")
target_sources(InsertPresetFocusedTests PRIVATE
    tests/selftest/InsertPresetFocusedTestsMain.cpp
    src/diagnostics/StabilityDiagnosticLog.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/diagnostics/UndoDiagnosticFileLog.cpp
    src/domain/Session.cpp
    src/domain/SessionHistory.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/SessionRouting.cpp
    src/domain/Track.cpp
    src/domain/PlacedClip.cpp
    src/domain/AudioClip.cpp
    src/domain/AudioMixdownProjectSettings.cpp
    src/io/AudioFileLoader.cpp
    src/io/MonoWavFileWriter.cpp
    src/io/ProjectFile.cpp
    src/plugins/PluginInsertHost.cpp
    src/plugins/isolation/IsolatedInsertHosting.cpp
    src/plugins/PluginEditorWindows.cpp
    src/transport/Transport.cpp)
target_include_directories(InsertPresetFocusedTests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(InsertPresetFocusedTests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
    JUCE_PLUGINHOST_VST3=1 JUCE_MODAL_LOOPS_PERMITTED=1)
target_link_libraries(InsertPresetFocusedTests
    PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_formats
        juce::juce_audio_devices
        juce::juce_audio_processors
        juce::juce_gui_extra
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags)
add_dependencies(InsertPresetFocusedTests PresetProbe_VST3)
if (MSVC)
    target_compile_options(InsertPresetFocusedTests PRIVATE /wd4458)
endif()

# Cohort rules for the shared MIDI editor (time, z-order, clipboard, extend). No audio device.
# Shared MIDI editor: helper rules plus a console fixture that hosts the real editor window,
# piano roll, and UndoRedoCoordinator. No audio device is opened.
juce_add_console_app(MidiEditorCohortFocusedTests PRODUCT_NAME "MidiEditorCohortFocusedTests")
target_sources(MidiEditorCohortFocusedTests PRIVATE
    tests/selftest/MidiEditorCohortFocusedTestsMain.cpp
    tests/selftest/MidiEditorProductionFlows.cpp
    src/app/UndoRedoCoordinator.cpp
    src/app/InstrumentMusicalUndoSnapshot.cpp
    src/diagnostics/DrumNameDiagnosticFileLog.cpp
    src/diagnostics/StabilityInvariants.cpp
    src/diagnostics/ExperimentalPlaybackRoutingLog.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/diagnostics/StabilityDiagnosticLog.cpp
    src/diagnostics/UndoDiagnosticFileLog.cpp
    src/domain/AudioClip.cpp
    src/domain/AudioMixdownProjectSettings.cpp
    src/domain/PlacedClip.cpp
    src/domain/Session.cpp
    src/domain/SessionHistory.cpp
    src/domain/SessionRouting.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/Track.cpp
    src/instruments/InstrumentTrackController.cpp
    src/io/AudioFileLoader.cpp
    src/io/InstrumentMidiClipExport.cpp
    src/io/ProjectFile.cpp
    src/plugins/ExperimentalInstrumentHost.cpp
    src/plugins/InstrumentCatalog.cpp
    src/plugins/PluginDiscovery.cpp
    src/plugins/PluginEditorWindows.cpp
    src/plugins/PluginInsertHost.cpp
    src/plugins/isolation/IsolatedInsertHosting.cpp
    src/plugins/Vst3ChildProcessScan.cpp
    src/transport/Transport.cpp
    src/ui/CollapsibleSideStrip.cpp
    src/ui/ForbiddenCursor.cpp
    src/ui/UiPlayheadClock.cpp
    src/ui/TimelineLocatorPainter.cpp
    src/ui/TimelineRulerView.cpp
    src/ui/TimelineViewportModel.cpp
    src/ui/experimental/ExperimentalMidiEditorWindow.cpp
    src/ui/WindowOwnership.cpp
    src/ui/experimental/ExperimentalMidiImport.cpp
    src/ui/experimental/ExperimentalMidiPatternPlayer.cpp
    src/ui/experimental/ExperimentalMidiPatternPlayerHostBinding.cpp
    src/ui/experimental/ExperimentalPianoRollCohort.cpp
    src/ui/experimental/ExperimentalPianoRollView.cpp)
target_include_directories(MidiEditorCohortFocusedTests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(MidiEditorCohortFocusedTests PRIVATE
    JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_PLUGINHOST_VST3=1 JUCE_MODAL_LOOPS_PERMITTED=1)
target_link_libraries(MidiEditorCohortFocusedTests PRIVATE
    juce::juce_audio_utils
    juce::juce_audio_processors
    juce::juce_audio_formats
    juce::juce_audio_devices
    juce::juce_cryptography
    juce::juce_gui_extra
    juce::juce_recommended_config_flags
    juce::juce_recommended_warning_flags)
if (MSVC)
    target_compile_options(MidiEditorCohortFocusedTests PRIVATE /wd4458)
endif()
juce_generate_juce_header(MidiEditorCohortFocusedTests)

# -----------------------------------------------------------------------------
# ArrangementMidiEventFocusedTests: three arrangement-window MIDI event bugs.
# Production MidiEventLane mouse handlers (paint during a drag, scissors through the undo
# command, several finished drags of one event). No audio device and no stability matrix.
# -----------------------------------------------------------------------------
juce_add_console_app(ArrangementMidiEventFocusedTests PRODUCT_NAME "ArrangementMidiEventFocusedTests")
target_sources(ArrangementMidiEventFocusedTests PRIVATE
    tests/selftest/ArrangementMidiEventFocusedTestsMain.cpp
    src/app/ArrangementEventSelectionCoordinator.cpp
    src/app/InstrumentMusicalUndoSnapshot.cpp
    src/app/InstrumentRuntimeCoordinator.cpp
    src/app/InstrumentTimelineRowCoordinator.cpp
    src/app/UndoRedoCoordinator.cpp
    src/audio/LatencySettingsStore.cpp
    src/diagnostics/DrumNameDiagnosticFileLog.cpp
    src/diagnostics/ExperimentalPlaybackRoutingLog.cpp
    src/diagnostics/PlaybackUiLoadLog.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/diagnostics/StabilityDiagnosticLog.cpp
    src/diagnostics/StabilityInvariants.cpp
    src/diagnostics/UndoDiagnosticFileLog.cpp
    src/domain/AudioClip.cpp
    src/domain/AudioMixdownProjectSettings.cpp
    src/domain/PlacedClip.cpp
    src/domain/Session.cpp
    src/domain/SessionHistory.cpp
    src/domain/SessionRouting.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/Track.cpp
    src/engine/CountInClickOutput.cpp
    src/engine/InstrumentRenderPool.cpp
    src/engine/LiveMidiInputBus.cpp
    src/engine/PlaybackEngine.cpp
    src/engine/PlaybackMixHelpers.cpp
    src/engine/ReadAheadRenderer.cpp
    src/engine/RecorderService.cpp
    src/engine/RoutingPlanBuilder.cpp
    src/engine/SoloMuteView.cpp
    src/instruments/InstrumentTrackController.cpp
    src/io/AudioFileLoader.cpp
    src/io/AudioWaveformCache.cpp
    src/io/MonoWavFileWriter.cpp
    src/io/ProjectFile.cpp
    src/plugins/ExperimentalInstrumentHost.cpp
    src/plugins/InstrumentCatalog.cpp
    src/plugins/PluginDiscovery.cpp
    src/plugins/PluginEditorWindows.cpp
    src/plugins/PluginInsertHost.cpp
    src/plugins/isolation/IsolatedInsertHosting.cpp
    src/plugins/Vst3ChildProcessScan.cpp
    src/transport/Transport.cpp
    src/ui/ClipWaveformView.cpp
    src/ui/ForbiddenCursor.cpp
    src/ui/InspectorPanControl.cpp
    src/ui/InspectorView.cpp
    src/ui/TimelineLocatorPainter.cpp
    src/ui/UiPlayheadClock.cpp
    src/ui/TimelineRulerView.cpp
    src/ui/TimelineViewportModel.cpp
    src/ui/TrackHeaderView.cpp
    src/ui/TrackLanesView.cpp
    src/ui/experimental/ExperimentalMidiPatternPlayer.cpp)
target_include_directories(ArrangementMidiEventFocusedTests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(ArrangementMidiEventFocusedTests PRIVATE
    JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_PLUGINHOST_VST3=1 JUCE_MODAL_LOOPS_PERMITTED=1
    JUCE_USE_MP3AUDIOFORMAT=1)
target_link_libraries(ArrangementMidiEventFocusedTests PRIVATE
    juce::juce_audio_utils
    juce::juce_audio_processors
    juce::juce_audio_formats
    juce::juce_audio_devices
    juce::juce_cryptography
    juce::juce_gui_extra
    juce::juce_recommended_config_flags
    juce::juce_recommended_warning_flags)
if (MSVC)
    target_compile_options(ArrangementMidiEventFocusedTests PRIVATE /wd4458)
endif()
juce_generate_juce_header(ArrangementMidiEventFocusedTests)
# -----------------------------------------------------------------------------
# InsertSilenceFocusedTests: Insert silence through the production command, the ruler's right-click
# menu, the Edit menu model and the dialog; audio split / move, MIDI split with resumed notes and
# the render snapshot (sustain, CC), Off / muted / MIDI rows, locators, undo / redo, save.
# -----------------------------------------------------------------------------
juce_add_console_app(InsertSilenceFocusedTests PRODUCT_NAME "InsertSilenceFocusedTests")
target_sources(InsertSilenceFocusedTests PRIVATE
    tests/selftest/InsertSilenceFocusedTestsMain.cpp
    src/app/InsertSilenceCommand.cpp
    src/app/MainMenuModel.cpp
    src/ui/InsertSilenceDialog.cpp
    src/app/ArrangementEventSelectionCoordinator.cpp
    src/app/InstrumentMusicalUndoSnapshot.cpp
    src/app/InstrumentRuntimeCoordinator.cpp
    src/app/InstrumentTimelineRowCoordinator.cpp
    src/app/UndoRedoCoordinator.cpp
    src/audio/LatencySettingsStore.cpp
    src/diagnostics/DrumNameDiagnosticFileLog.cpp
    src/diagnostics/ExperimentalPlaybackRoutingLog.cpp
    src/diagnostics/PlaybackUiLoadLog.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/diagnostics/StabilityDiagnosticLog.cpp
    src/diagnostics/StabilityInvariants.cpp
    src/diagnostics/UndoDiagnosticFileLog.cpp
    src/domain/AudioClip.cpp
    src/domain/AudioMixdownProjectSettings.cpp
    src/domain/PlacedClip.cpp
    src/domain/Session.cpp
    src/domain/SessionHistory.cpp
    src/domain/SessionRouting.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/Track.cpp
    src/engine/CountInClickOutput.cpp
    src/engine/InstrumentRenderPool.cpp
    src/engine/LiveMidiInputBus.cpp
    src/engine/PlaybackEngine.cpp
    src/engine/PlaybackMixHelpers.cpp
    src/engine/ReadAheadRenderer.cpp
    src/engine/RecorderService.cpp
    src/engine/RoutingPlanBuilder.cpp
    src/engine/SoloMuteView.cpp
    src/instruments/InstrumentTrackController.cpp
    src/io/AudioFileLoader.cpp
    src/io/AudioWaveformCache.cpp
    src/io/MonoWavFileWriter.cpp
    src/io/ProjectFile.cpp
    src/plugins/ExperimentalInstrumentHost.cpp
    src/plugins/InstrumentCatalog.cpp
    src/plugins/PluginDiscovery.cpp
    src/plugins/PluginEditorWindows.cpp
    src/plugins/PluginInsertHost.cpp
    src/plugins/isolation/IsolatedInsertHosting.cpp
    src/plugins/Vst3ChildProcessScan.cpp
    src/transport/Transport.cpp
    src/ui/ClipWaveformView.cpp
    src/ui/ForbiddenCursor.cpp
    src/ui/InspectorPanControl.cpp
    src/ui/InspectorView.cpp
    src/ui/TimelineLocatorPainter.cpp
    src/ui/UiPlayheadClock.cpp
    src/ui/TimelineRulerView.cpp
    src/ui/TimelineViewportModel.cpp
    src/ui/TrackHeaderView.cpp
    src/ui/TrackLanesView.cpp
    src/ui/experimental/ExperimentalMidiPatternPlayer.cpp)
target_include_directories(InsertSilenceFocusedTests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(InsertSilenceFocusedTests PRIVATE
    JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_PLUGINHOST_VST3=1 JUCE_MODAL_LOOPS_PERMITTED=1
    JUCE_USE_MP3AUDIOFORMAT=1)
target_link_libraries(InsertSilenceFocusedTests PRIVATE
    juce::juce_audio_utils
    juce::juce_audio_processors
    juce::juce_audio_formats
    juce::juce_audio_devices
    juce::juce_cryptography
    juce::juce_gui_extra
    juce::juce_recommended_config_flags
    juce::juce_recommended_warning_flags)
if (MSVC)
    target_compile_options(InsertSilenceFocusedTests PRIVATE /wd4458)
endif()
juce_generate_juce_header(InsertSilenceFocusedTests)
# -----------------------------------------------------------------------------
# MidiEditorRebindFocusedTests: the MIDI editor kept open through arrangement Copy / Paste onto
# another instrument track, double-click, audition and note drags. Production presenter, window,
# clipboard, lanes, runtime and undo; a deterministic test instrument + MIDI capture per host.
# -----------------------------------------------------------------------------
juce_add_console_app(MidiEditorRebindFocusedTests PRODUCT_NAME "MidiEditorRebindFocusedTests")
target_sources(MidiEditorRebindFocusedTests PRIVATE
    tests/selftest/MidiEditorRebindFocusedTestsMain.cpp
    src/app/ArrangementEventMerge.cpp
    src/app/ArrangementMergeCoordinator.cpp
    src/io/ProjectAudioImport.cpp
    src/app/InsertSilenceCommand.cpp
    src/app/WindowPlacementGroups.cpp
    src/app/WindowPlacementGroupsCoordinator.cpp
    src/ui/UiLayoutSettingsStore.cpp
    src/app/ArrangementEventSelectionCoordinator.cpp
    src/app/ClipPasteboardController.cpp
    src/app/InstrumentMusicalUndoSnapshot.cpp
    src/app/InstrumentRuntimeCoordinator.cpp
    src/app/InstrumentTimelineRowCoordinator.cpp
    src/app/MidiEditorPresenter.cpp
    src/app/ProjectMainWindowBounds.cpp
    src/app/UndoRedoCoordinator.cpp
    src/audio/LatencySettingsStore.cpp
    src/diagnostics/DrumNameDiagnosticFileLog.cpp
    src/diagnostics/ExperimentalPlaybackRoutingLog.cpp
    src/diagnostics/PlaybackUiLoadLog.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/diagnostics/StabilityDiagnosticLog.cpp
    src/diagnostics/StabilityInvariants.cpp
    src/diagnostics/UndoDiagnosticFileLog.cpp
    src/domain/AudioClip.cpp
    src/domain/AudioMixdownProjectSettings.cpp
    src/domain/PlacedClip.cpp
    src/domain/Session.cpp
    src/domain/SessionHistory.cpp
    src/domain/SessionRouting.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/Track.cpp
    src/engine/CountInClickOutput.cpp
    src/engine/InstrumentRenderPool.cpp
    src/engine/LiveMidiInputBus.cpp
    src/engine/PlaybackEngine.cpp
    src/engine/PlaybackMixHelpers.cpp
    src/engine/ReadAheadRenderer.cpp
    src/engine/RecorderService.cpp
    src/engine/RoutingPlanBuilder.cpp
    src/engine/SoloMuteView.cpp
    src/instruments/InstrumentTrackController.cpp
    src/io/AudioFileLoader.cpp
    src/io/AudioWaveformCache.cpp
    src/io/InstrumentMidiClipExport.cpp
    src/io/MonoWavFileWriter.cpp
    src/io/ProjectFile.cpp
    src/plugins/ExperimentalInstrumentHost.cpp
    src/plugins/InstrumentCatalog.cpp
    src/plugins/PluginDiscovery.cpp
    src/plugins/PluginEditorWindows.cpp
    src/plugins/PluginInsertHost.cpp
    src/plugins/isolation/IsolatedInsertHosting.cpp
    src/plugins/Vst3ChildProcessScan.cpp
    src/transport/Transport.cpp
    src/ui/ClipWaveformView.cpp
    src/ui/CollapsibleSideStrip.cpp
    src/ui/ForbiddenCursor.cpp
    src/ui/InspectorPanControl.cpp
    src/ui/InspectorView.cpp
    src/ui/TimelineLocatorPainter.cpp
    src/ui/UiPlayheadClock.cpp
    src/ui/TimelineRulerView.cpp
    src/ui/TimelineViewportModel.cpp
    src/ui/TrackHeaderView.cpp
    src/ui/TrackLanesView.cpp
    src/ui/experimental/ExperimentalMidiEditorWindow.cpp
    src/ui/WindowOwnership.cpp
    src/ui/experimental/ExperimentalMidiImport.cpp
    src/ui/experimental/ExperimentalMidiPatternPlayer.cpp
    src/ui/experimental/ExperimentalMidiPatternPlayerHostBinding.cpp
    src/ui/experimental/ExperimentalPianoRollCohort.cpp
    src/ui/experimental/ExperimentalPianoRollView.cpp)
target_include_directories(MidiEditorRebindFocusedTests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(MidiEditorRebindFocusedTests PRIVATE
    JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_PLUGINHOST_VST3=1 JUCE_MODAL_LOOPS_PERMITTED=1
    JUCE_USE_MP3AUDIOFORMAT=1)
target_link_libraries(MidiEditorRebindFocusedTests PRIVATE
    juce::juce_audio_utils
    juce::juce_audio_processors
    juce::juce_audio_formats
    juce::juce_audio_devices
    juce::juce_cryptography
    juce::juce_gui_extra
    juce::juce_recommended_config_flags
    juce::juce_recommended_warning_flags)
if (MSVC)
    target_compile_options(MidiEditorRebindFocusedTests PRIVATE /wd4458)
endif()
juce_generate_juce_header(MidiEditorRebindFocusedTests)

# -----------------------------------------------------------------------------
# EventMergeFocusedTests: "Merge events" through ArrangementMergeCoordinator with the real lanes
# (right-click), UndoRedoCoordinator, instrument / MIDI controllers and a saved temp project
# (Audio folder, float WAV, save + reload, a provoked file error). Audio parity through the
# production strip renderer, MIDI parity through the production render bake. No audio device.
# -----------------------------------------------------------------------------
juce_add_console_app(EventMergeFocusedTests PRODUCT_NAME "EventMergeFocusedTests")
target_sources(EventMergeFocusedTests PRIVATE
    tests/selftest/EventMergeFocusedTestsMain.cpp
    src/io/InstrumentMidiClipExport.cpp
    src/app/ArrangementEventMerge.cpp
    src/app/ArrangementMergeCoordinator.cpp
    src/app/ArrangementEventSelectionCoordinator.cpp
    src/app/InstrumentMusicalUndoSnapshot.cpp
    src/app/InstrumentRuntimeCoordinator.cpp
    src/app/InstrumentTimelineRowCoordinator.cpp
    src/app/UndoRedoCoordinator.cpp
    src/audio/LatencySettingsStore.cpp
    src/diagnostics/DrumNameDiagnosticFileLog.cpp
    src/diagnostics/ExperimentalPlaybackRoutingLog.cpp
    src/diagnostics/PlaybackUiLoadLog.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/diagnostics/StabilityDiagnosticLog.cpp
    src/diagnostics/StabilityInvariants.cpp
    src/diagnostics/UndoDiagnosticFileLog.cpp
    src/domain/AudioClip.cpp
    src/domain/AudioMixdownProjectSettings.cpp
    src/domain/PlacedClip.cpp
    src/domain/Session.cpp
    src/domain/SessionHistory.cpp
    src/domain/SessionRouting.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/Track.cpp
    src/engine/CountInClickOutput.cpp
    src/engine/InstrumentRenderPool.cpp
    src/engine/LiveMidiInputBus.cpp
    src/engine/PlaybackEngine.cpp
    src/engine/PlaybackMixHelpers.cpp
    src/engine/ReadAheadRenderer.cpp
    src/engine/RecorderService.cpp
    src/engine/RoutingPlanBuilder.cpp
    src/engine/SoloMuteView.cpp
    src/instruments/InstrumentTrackController.cpp
    src/io/AudioFileLoader.cpp
    src/io/AudioWaveformCache.cpp
    src/io/MonoWavFileWriter.cpp
    src/io/ProjectAudioImport.cpp
    src/io/ProjectFile.cpp
    src/plugins/ExperimentalInstrumentHost.cpp
    src/plugins/InstrumentCatalog.cpp
    src/plugins/PluginDiscovery.cpp
    src/plugins/PluginEditorWindows.cpp
    src/plugins/PluginInsertHost.cpp
    src/plugins/isolation/IsolatedInsertHosting.cpp
    src/plugins/Vst3ChildProcessScan.cpp
    src/transport/Transport.cpp
    src/ui/ClipWaveformView.cpp
    src/ui/ForbiddenCursor.cpp
    src/ui/InspectorPanControl.cpp
    src/ui/InspectorView.cpp
    src/ui/TimelineLocatorPainter.cpp
    src/ui/UiPlayheadClock.cpp
    src/ui/TimelineRulerView.cpp
    src/ui/TimelineViewportModel.cpp
    src/ui/TrackHeaderView.cpp
    src/ui/TrackLanesView.cpp
    src/ui/experimental/ExperimentalMidiPatternPlayer.cpp)
target_include_directories(EventMergeFocusedTests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(EventMergeFocusedTests PRIVATE
    JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_PLUGINHOST_VST3=1 JUCE_MODAL_LOOPS_PERMITTED=1
    JUCE_USE_MP3AUDIOFORMAT=1)
target_link_libraries(EventMergeFocusedTests PRIVATE
    juce::juce_audio_utils
    juce::juce_audio_processors
    juce::juce_audio_formats
    juce::juce_audio_devices
    juce::juce_cryptography
    juce::juce_gui_extra
    juce::juce_recommended_config_flags
    juce::juce_recommended_warning_flags)
if (MSVC)
    target_compile_options(EventMergeFocusedTests PRIVATE /wd4458)
endif()
juce_generate_juce_header(EventMergeFocusedTests)

# -----------------------------------------------------------------------------
# ExportLevelFocusedTests: export level / click diagnosis + level-meter regression. `--analyze <dir>`
# measures the WAV/MP3 files written by `MiniDAWLab.exe --stability-export-levels` (JUCE WAV reader
# + JUCE MP3 decoder to float, 4x oversampled peak estimate, edge transients, MP3-vs-WAV alignment).
# Default mode: the PRODUCTION PlaybackEngine's realtime callback (stub device) vs
# `renderOfflineMixdownBlock` sample-identity on a deterministic tone session (fader / pan / mute /
# master), the LevelMeterAccumulator, the ChannelFaderScale mapping and the -inf/0/+6 dB project round trip.
# -----------------------------------------------------------------------------
juce_add_console_app(ExportLevelFocusedTests PRODUCT_NAME "ExportLevelFocusedTests")
target_sources(ExportLevelFocusedTests PRIVATE
    tests/selftest/ExportLevelFocusedTestsMain.cpp
    src/diagnostics/StabilityDiagnosticLog.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/diagnostics/UndoDiagnosticFileLog.cpp
    src/diagnostics/PlaybackUiLoadLog.cpp
    src/diagnostics/ExperimentalPlaybackRoutingLog.cpp
    src/domain/Session.cpp
    src/domain/SessionHistory.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/SessionRouting.cpp
    src/domain/Track.cpp
    src/domain/PlacedClip.cpp
    src/domain/AudioClip.cpp
    src/domain/AudioMixdownProjectSettings.cpp
    src/engine/PlaybackEngine.cpp
    src/engine/ReadAheadRenderer.cpp
    src/engine/InstrumentRenderPool.cpp
    src/engine/PlaybackMixHelpers.cpp
    src/engine/SoloMuteView.cpp
    src/engine/RoutingPlanBuilder.cpp
    src/engine/RecorderService.cpp
    src/engine/CountInClickOutput.cpp
    src/engine/LiveMidiInputBus.cpp
    src/io/AudioFileLoader.cpp
    src/io/MonoWavFileWriter.cpp
    src/io/ProjectFile.cpp
    src/plugins/PluginInsertHost.cpp
    src/plugins/isolation/IsolatedInsertHosting.cpp
    src/plugins/PluginEditorWindows.cpp
    src/transport/Transport.cpp)
target_include_directories(ExportLevelFocusedTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(ExportLevelFocusedTests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
    JUCE_PLUGINHOST_VST3=1 JUCE_MODAL_LOOPS_PERMITTED=1 JUCE_USE_MP3AUDIOFORMAT=1)
target_link_libraries(ExportLevelFocusedTests
    PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_formats
        juce::juce_audio_devices
        juce::juce_audio_processors
        juce::juce_gui_extra
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)
if (MSVC)
    target_compile_options(ExportLevelFocusedTests PRIVATE /wd4458)
endif()
# PlaybackEngine.cpp includes app/ShortcutDiagnostics.h, which uses the generated JuceHeader.h.
juce_generate_juce_header(ExportLevelFocusedTests)

# -----------------------------------------------------------------------------
# InstrumentParallelFocusedTests: parallel live-instrument generation (engine/InstrumentRenderPool).
# The PRODUCTION PlaybackEngine callback + REAL ExperimentalInstrumentHost objects carrying a
# deterministic test instrument (host test seam, no VST3): serial vs parallel bit-identity, one
# processBlock per host per block, Off / muted / instrument-less rows, Group + send routing, the
# small-workload fallback and the 0-worker override, offline mixdown parity, publish-before-destroy
# and device stop / start under a running device thread. Device-free, deterministic.
# -----------------------------------------------------------------------------
juce_add_console_app(InstrumentParallelFocusedTests PRODUCT_NAME "InstrumentParallelFocusedTests")
target_sources(InstrumentParallelFocusedTests PRIVATE
    tests/selftest/InstrumentParallelFocusedTestsMain.cpp
    src/diagnostics/StabilityDiagnosticLog.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/diagnostics/UndoDiagnosticFileLog.cpp
    src/diagnostics/PlaybackUiLoadLog.cpp
    src/diagnostics/ExperimentalPlaybackRoutingLog.cpp
    src/diagnostics/DrumNameDiagnosticFileLog.cpp
    src/domain/Session.cpp
    src/domain/SessionHistory.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/SessionRouting.cpp
    src/domain/Track.cpp
    src/domain/PlacedClip.cpp
    src/domain/AudioClip.cpp
    src/domain/AudioMixdownProjectSettings.cpp
    src/engine/PlaybackEngine.cpp
    src/engine/ReadAheadRenderer.cpp
    src/engine/InstrumentRenderPool.cpp
    src/engine/PlaybackMixHelpers.cpp
    src/engine/SoloMuteView.cpp
    src/engine/RoutingPlanBuilder.cpp
    src/engine/RecorderService.cpp
    src/engine/CountInClickOutput.cpp
    src/engine/LiveMidiInputBus.cpp
    src/io/AudioFileLoader.cpp
    src/io/MonoWavFileWriter.cpp
    src/io/ProjectFile.cpp
    src/plugins/ExperimentalInstrumentHost.cpp
    src/plugins/PluginInsertHost.cpp
    src/plugins/isolation/IsolatedInsertHosting.cpp
    src/plugins/PluginEditorWindows.cpp
    src/plugins/Vst3ChildProcessScan.cpp
    src/plugins/PluginDiscovery.cpp
    src/plugins/InstrumentCatalog.cpp
    src/ui/experimental/ExperimentalMidiPatternPlayer.cpp
    src/transport/Transport.cpp)
target_include_directories(InstrumentParallelFocusedTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(InstrumentParallelFocusedTests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
    JUCE_PLUGINHOST_VST3=1 JUCE_MODAL_LOOPS_PERMITTED=1 JUCE_USE_MP3AUDIOFORMAT=1)
target_link_libraries(InstrumentParallelFocusedTests
    PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_formats
        juce::juce_audio_devices
        juce::juce_audio_processors
        juce::juce_audio_utils
        juce::juce_cryptography
        juce::juce_gui_extra
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)
if (MSVC)
    target_compile_options(InstrumentParallelFocusedTests PRIVATE /wd4458)
endif()
juce_generate_juce_header(InstrumentParallelFocusedTests)

# -----------------------------------------------------------------------------
# AudioStripParallelFocusedTests: Stage A1 — parallel audio-row channel strips (one render-pool job
# per routing-plan audio row: clip segments + pre-gain + Pre/Post inserts + fader + pan into the
# row's own stage buffer; callback sums in plan order after the join). The PRODUCTION PlaybackEngine
# callback with the transport PLAYING, REAL PluginInsertHost chains carrying deterministic test
# insert processors (host test seam, no VST3) and REAL instrument hosts in the same combined batch:
# serial vs parallel bit-identity, cycle-wrap split blocks (segment order, per-segment playhead,
# clip-content regression for the staged-path offset defects), monitored rows, Mute/Off, chain
# swap + device stop/start under jobs, the >192-row serial-fallback capacity rule, 0-worker serial
# mode through the job code, and offline mixdown parity. Device-free, deterministic.
# -----------------------------------------------------------------------------
juce_add_console_app(AudioStripParallelFocusedTests PRODUCT_NAME "AudioStripParallelFocusedTests")
target_sources(AudioStripParallelFocusedTests PRIVATE
    tests/selftest/AudioStripParallelFocusedTestsMain.cpp
    src/diagnostics/StabilityDiagnosticLog.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/diagnostics/UndoDiagnosticFileLog.cpp
    src/diagnostics/PlaybackUiLoadLog.cpp
    src/diagnostics/ExperimentalPlaybackRoutingLog.cpp
    src/diagnostics/DrumNameDiagnosticFileLog.cpp
    src/domain/Session.cpp
    src/domain/SessionHistory.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/SessionRouting.cpp
    src/domain/Track.cpp
    src/domain/PlacedClip.cpp
    src/domain/AudioClip.cpp
    src/domain/AudioMixdownProjectSettings.cpp
    src/engine/PlaybackEngine.cpp
    src/engine/ReadAheadRenderer.cpp
    src/engine/InstrumentRenderPool.cpp
    src/engine/PlaybackMixHelpers.cpp
    src/engine/SoloMuteView.cpp
    src/engine/RoutingPlanBuilder.cpp
    src/engine/RecorderService.cpp
    src/engine/CountInClickOutput.cpp
    src/engine/LiveMidiInputBus.cpp
    src/io/AudioFileLoader.cpp
    src/io/MonoWavFileWriter.cpp
    src/io/ProjectFile.cpp
    src/plugins/ExperimentalInstrumentHost.cpp
    src/plugins/PluginInsertHost.cpp
    src/plugins/isolation/IsolatedInsertHosting.cpp
    src/plugins/PluginEditorWindows.cpp
    src/plugins/Vst3ChildProcessScan.cpp
    src/plugins/PluginDiscovery.cpp
    src/plugins/InstrumentCatalog.cpp
    src/ui/experimental/ExperimentalMidiPatternPlayer.cpp
    src/transport/Transport.cpp)
target_include_directories(AudioStripParallelFocusedTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(AudioStripParallelFocusedTests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
    JUCE_PLUGINHOST_VST3=1 JUCE_MODAL_LOOPS_PERMITTED=1 JUCE_USE_MP3AUDIOFORMAT=1)
target_link_libraries(AudioStripParallelFocusedTests
    PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_formats
        juce::juce_audio_devices
        juce::juce_audio_processors
        juce::juce_audio_utils
        juce::juce_cryptography
        juce::juce_gui_extra
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)
if (MSVC)
    target_compile_options(AudioStripParallelFocusedTests PRIVATE /wd4458)
endif()
juce_generate_juce_header(AudioStripParallelFocusedTests)

# -----------------------------------------------------------------------------
# ReadAheadPrototypeFocusedTests: experimental audio-row read-ahead prototype (Stage B,
# docs/READAHEAD_PROTOTYPE.md). These tests set the depth themselves; the app's
# default-on choice lives in ReadAheadStartupFocusedTests. The PRODUCTION
# PlaybackEngine callback + a deterministic PUMP-mode read-ahead renderer (the test is the worker)
# with a STATE-DEPENDENT probe insert recording playhead positions: flag-off bit-identity in stable
# playback (adoption included), exactly-once contiguous streams, delayed-worker miss = counted
# silence, stale discards, stop/replay residue (documented), seek resets, gapless Monitor drain,
# chain removal under ownership (publish-before-destroy + quiesce), cycle adoption gate, and one
# real worker-thread smoke run. Device-free, deterministic (except the labeled smoke timing).
# -----------------------------------------------------------------------------
juce_add_console_app(ReadAheadPrototypeFocusedTests PRODUCT_NAME "ReadAheadPrototypeFocusedTests")
target_sources(ReadAheadPrototypeFocusedTests PRIVATE
    tests/selftest/ReadAheadPrototypeFocusedTestsMain.cpp
    src/diagnostics/StabilityDiagnosticLog.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/diagnostics/UndoDiagnosticFileLog.cpp
    src/diagnostics/PlaybackUiLoadLog.cpp
    src/diagnostics/ExperimentalPlaybackRoutingLog.cpp
    src/diagnostics/DrumNameDiagnosticFileLog.cpp
    src/domain/Session.cpp
    src/domain/SessionHistory.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/SessionRouting.cpp
    src/domain/Track.cpp
    src/domain/PlacedClip.cpp
    src/domain/AudioClip.cpp
    src/domain/AudioMixdownProjectSettings.cpp
    src/engine/PlaybackEngine.cpp
    src/engine/ReadAheadRenderer.cpp
    src/engine/InstrumentRenderPool.cpp
    src/engine/PlaybackMixHelpers.cpp
    src/engine/SoloMuteView.cpp
    src/engine/RoutingPlanBuilder.cpp
    src/engine/RecorderService.cpp
    src/engine/CountInClickOutput.cpp
    src/engine/LiveMidiInputBus.cpp
    src/io/AudioFileLoader.cpp
    src/io/MonoWavFileWriter.cpp
    src/io/ProjectFile.cpp
    src/plugins/ExperimentalInstrumentHost.cpp
    src/plugins/PluginInsertHost.cpp
    src/plugins/isolation/IsolatedInsertHosting.cpp
    src/plugins/PluginEditorWindows.cpp
    src/plugins/Vst3ChildProcessScan.cpp
    src/plugins/PluginDiscovery.cpp
    src/plugins/InstrumentCatalog.cpp
    src/ui/experimental/ExperimentalMidiPatternPlayer.cpp
    src/transport/Transport.cpp)
target_include_directories(ReadAheadPrototypeFocusedTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(ReadAheadPrototypeFocusedTests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
    JUCE_PLUGINHOST_VST3=1 JUCE_MODAL_LOOPS_PERMITTED=1 JUCE_USE_MP3AUDIOFORMAT=1)
target_link_libraries(ReadAheadPrototypeFocusedTests
    PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_formats
        juce::juce_audio_devices
        juce::juce_audio_processors
        juce::juce_audio_utils
        juce::juce_cryptography
        juce::juce_gui_extra
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)
if (MSVC)
    target_compile_options(ReadAheadPrototypeFocusedTests PRIVATE /wd4458)
endif()
juce_generate_juce_header(ReadAheadPrototypeFocusedTests)

# -----------------------------------------------------------------------------
# ReadAheadStartupFocusedTests: the 1.3.1 on/off choice only (not the renderer).
# Isolated preference files, CLI priority, and the Audio Settings checkbox section
# in a real native window. Does not open an audio device.
# -----------------------------------------------------------------------------
juce_add_console_app(ReadAheadStartupFocusedTests PRODUCT_NAME "ReadAheadStartupFocusedTests")
target_sources(ReadAheadStartupFocusedTests PRIVATE
    tests/selftest/ReadAheadStartupFocusedTestsMain.cpp
    src/engine/ReadAheadStartupConfig.cpp
    src/ui/ReadAheadPreferenceSection.cpp)
target_include_directories(ReadAheadStartupFocusedTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(ReadAheadStartupFocusedTests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
    JUCE_MODAL_LOOPS_PERMITTED=1)
target_link_libraries(ReadAheadStartupFocusedTests
    PRIVATE
        juce::juce_core
        juce::juce_events
        juce::juce_graphics
        juce::juce_gui_basics
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)
juce_generate_juce_header(ReadAheadStartupFocusedTests)

# -----------------------------------------------------------------------------
# LiveMidiRecordingFocusedTests: live MIDI input slice — the realtime LiveMidiInputBus (device-thread
# push, routing by device slot / channel filter, delivery with sample offsets and the row's output
# mapping, live-note ownership across setting changes / Monitor off / device loss / host swap,
# overflow handling, capture stamps, the two time mappings), the take builder (note pairing,
# boundaries, controller state, tempo / rate math), the v24 project round trip (MIDI input
# assignment, pitch bend) and pitch-bend MIDI export. Device-free and deterministic.
# -----------------------------------------------------------------------------
juce_add_console_app(LiveMidiRecordingFocusedTests PRODUCT_NAME "LiveMidiRecordingFocusedTests")
target_sources(LiveMidiRecordingFocusedTests PRIVATE
    tests/selftest/LiveMidiRecordingFocusedTestsMain.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/SessionRouting.cpp
    src/domain/Track.cpp
    src/domain/PlacedClip.cpp
    src/domain/AudioClip.cpp
    src/domain/AudioMixdownProjectSettings.cpp
    src/engine/LiveMidiInputBus.cpp
    src/io/InstrumentMidiClipExport.cpp
    src/io/ProjectFile.cpp)
target_include_directories(LiveMidiRecordingFocusedTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(LiveMidiRecordingFocusedTests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
    JUCE_PLUGINHOST_VST3=1 JUCE_MODAL_LOOPS_PERMITTED=1)
target_link_libraries(LiveMidiRecordingFocusedTests
    PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_formats
        juce::juce_audio_devices
        juce::juce_audio_processors
        juce::juce_gui_extra
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)
if (MSVC)
    target_compile_options(LiveMidiRecordingFocusedTests PRIVATE /wd4458)
endif()

# -----------------------------------------------------------------------------
# TrackHeaderColumnFocusedTests: the shared track-header column width. Drives the PRODUCTION
# TrackHeaderView geometry + offscreen paint per row-kind model at the old 120 px (negative control:
# the clipped Arm cell the user reported), the current minimum (154) and default (166, both grew
# when the Solo cell was added), the pure clamp formula every boundary-sharing view uses (including
# clamping old narrower saved widths UP), and the app-wide UiLayoutSettingsStore round trip.
# No audio device, no window, no VST3 hosting.
# -----------------------------------------------------------------------------
juce_add_console_app(TrackHeaderColumnFocusedTests PRODUCT_NAME "TrackHeaderColumnFocusedTests")
target_sources(TrackHeaderColumnFocusedTests PRIVATE
    tests/selftest/TrackHeaderColumnFocusedTestsMain.cpp
    src/ui/TrackHeaderView.cpp
    src/ui/ForbiddenCursor.cpp
    src/ui/UiLayoutSettingsStore.cpp)
target_include_directories(TrackHeaderColumnFocusedTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(TrackHeaderColumnFocusedTests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
    JUCE_PLUGINHOST_VST3=0 JUCE_MODAL_LOOPS_PERMITTED=1)
target_link_libraries(TrackHeaderColumnFocusedTests
    PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_formats
        juce::juce_audio_devices
        # TrackLanesView.h compile-time deps (PluginInsertHost.h / instrument headers).
        juce::juce_audio_processors
        juce::juce_gui_basics
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)

# -----------------------------------------------------------------------------
# WaveformReloadFocusedTests: waveform display after a real project save/reload. Drives the
# PRODUCTION Session save/load path and the PRODUCTION ClipWaveformView paint pipeline (raster
# cache + AudioWaveformCache pyramid) offscreen, asserting waveform pixels and writing PNG
# evidence. No audio device, no window, no VST3 hosting (plugin/instrument entry points that
# Session.cpp references are satisfied by never-executed link stubs in the test main).
# -----------------------------------------------------------------------------
juce_add_console_app(WaveformReloadFocusedTests PRODUCT_NAME "WaveformReloadFocusedTests")
target_sources(WaveformReloadFocusedTests PRIVATE
    tests/selftest/WaveformReloadFocusedTestsMain.cpp
    src/domain/Session.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/SessionRouting.cpp
    src/domain/Track.cpp
    src/domain/PlacedClip.cpp
    src/domain/AudioClip.cpp
    src/domain/AudioMixdownProjectSettings.cpp
    src/io/AudioFileLoader.cpp
    src/io/AudioWaveformCache.cpp
    src/io/MonoWavFileWriter.cpp
    src/io/ProjectFile.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/diagnostics/UndoDiagnosticFileLog.cpp
    src/transport/Transport.cpp
    src/ui/ClipWaveformView.cpp
    src/ui/TimelineViewportModel.cpp
    src/ui/TimelineRulerView.cpp
    src/ui/TimelineLocatorPainter.cpp
    src/ui/UiPlayheadClock.cpp
    src/ui/ForbiddenCursor.cpp)
target_include_directories(WaveformReloadFocusedTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(WaveformReloadFocusedTests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
    JUCE_PLUGINHOST_VST3=0 JUCE_MODAL_LOOPS_PERMITTED=1)
target_link_libraries(WaveformReloadFocusedTests
    PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_formats
        juce::juce_audio_devices
        juce::juce_audio_processors
        juce::juce_gui_basics
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)

# -----------------------------------------------------------------------------
# TrackRowHeightFocusedTests: shared track heights Small/Medium/Large. Drives the PRODUCTION
# TrackLanesView offscreen (real Session / Transport / vertical scroll model): preset commands
# change every row kind incl. off-viewport rows, individual resize min = Small with Custom status,
# new-track default = last chosen preset, Duplicate keeps the source height, v26 persistence
# (root trackRowHeightPreset + tracks[].rowHeight) incl. pre-v26 and malformed values, and the
# production vertical-layout verification after mid-list resizes. No audio device, no window, no
# VST3 hosting (plugin/instrument entry points are satisfied by never-executed link stubs).
# -----------------------------------------------------------------------------
juce_add_console_app(TrackRowHeightFocusedTests PRODUCT_NAME "TrackRowHeightFocusedTests")
target_sources(TrackRowHeightFocusedTests PRIVATE
    tests/selftest/TrackRowHeightFocusedTestsMain.cpp
    src/app/TransportLayoutHelper.cpp
    src/audio/LatencySettingsStore.cpp
    src/domain/Session.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/SessionRouting.cpp
    src/domain/Track.cpp
    src/domain/PlacedClip.cpp
    src/domain/AudioClip.cpp
    src/domain/AudioMixdownProjectSettings.cpp
    src/engine/RecorderService.cpp
    src/io/AudioFileLoader.cpp
    src/io/AudioWaveformCache.cpp
    src/io/MonoWavFileWriter.cpp
    src/io/ProjectFile.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/diagnostics/UndoDiagnosticFileLog.cpp
    src/transport/Transport.cpp
    src/ui/ClipWaveformView.cpp
    src/ui/CollapsibleSideStrip.cpp
    src/ui/EditToolIconStrip.cpp
    src/ui/ToolStripIconImages.cpp
    src/ui/TimelineViewportModel.cpp
    src/ui/TimelineRulerView.cpp
    src/ui/TimelineLocatorPainter.cpp
    src/ui/TrackHeaderView.cpp
    src/ui/TrackLanesView.cpp
    src/ui/UiPlayheadClock.cpp
    src/ui/ForbiddenCursor.cpp)
target_include_directories(TrackRowHeightFocusedTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(TrackRowHeightFocusedTests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
    JUCE_PLUGINHOST_VST3=0 JUCE_MODAL_LOOPS_PERMITTED=1)
juce_generate_juce_header(TrackRowHeightFocusedTests)
target_link_libraries(TrackRowHeightFocusedTests
    PRIVATE
        MiniDAWLabToolStripIcons # EditToolIconStrip icons (toolbar layout test)
        juce::juce_audio_basics
        juce::juce_audio_formats
        juce::juce_audio_devices
        juce::juce_audio_processors
        juce::juce_gui_basics
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)

# -----------------------------------------------------------------------------
# MixerFocusedTests: the mixer slice without a window or a device — TrackMeterBank slots and
# drains, LevelMeterHub fan-out (Inspector + mixer receive every window once, Master under its id,
# hidden views cost nothing, acknowledgement), MixerSectionLayout alignment, an OFFSCREEN
# MixerChannelStrip bound to a non-active TrackId editing only that row through the production
# Session setters, per-kind controls, and the ui-layout.xml mixer round trip. Plugin / instrument
# entry points Session.cpp references are satisfied by never-executed link stubs in the test main.
# -----------------------------------------------------------------------------
juce_add_console_app(MixerFocusedTests PRODUCT_NAME "MixerFocusedTests")
target_sources(MixerFocusedTests PRIVATE
    tests/selftest/MixerFocusedTestsMain.cpp
    src/domain/Session.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/SessionRouting.cpp
    src/domain/Track.cpp
    src/domain/PlacedClip.cpp
    src/domain/AudioClip.cpp
    src/domain/AudioMixdownProjectSettings.cpp
    src/io/AudioFileLoader.cpp
    src/io/MonoWavFileWriter.cpp
    src/io/ProjectFile.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/diagnostics/UndoDiagnosticFileLog.cpp
    src/transport/Transport.cpp
    src/ui/ChannelFaderComponent.cpp
    src/ui/InspectorPanControl.cpp
    src/ui/LevelMeterComponent.cpp
    src/ui/LevelMeterHub.cpp
    src/ui/UiLayoutSettingsStore.cpp
    src/ui/mixer/MixerChannelStrip.cpp
    src/ui/mixer/MixerContentComponent.cpp
    src/ui/mixer/MixerWindow.cpp)
target_include_directories(MixerFocusedTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(MixerFocusedTests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
    JUCE_PLUGINHOST_VST3=0 JUCE_MODAL_LOOPS_PERMITTED=1)
target_link_libraries(MixerFocusedTests
    PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_formats
        juce::juce_audio_devices
        juce::juce_audio_processors
        juce::juce_gui_basics
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)

# -----------------------------------------------------------------------------
# WindowPlacementGroupsFocusedTests: saved window placement groups — the pure group set, the
# coordinator through the production save sequence (Session::saveProjectToFile / readProjectFile),
# two machine-local ui-layout.xml files, legacy projects, window_screen_fit on synthetic screens and
# a real DocumentWindow kept off the desktop, and the toolbar strip geometry. No device, no window
# on screen. Plugin / instrument entry points Session.cpp references are never-executed link stubs.
# -----------------------------------------------------------------------------
juce_add_console_app(WindowPlacementGroupsFocusedTests PRODUCT_NAME "WindowPlacementGroupsFocusedTests")
target_sources(WindowPlacementGroupsFocusedTests PRIVATE
    tests/selftest/WindowPlacementGroupsFocusedTestsMain.cpp
    src/app/ProjectMainWindowBounds.cpp
    src/app/WindowPlacementGroups.cpp
    src/app/WindowPlacementGroupsCoordinator.cpp
    src/domain/Session.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/SessionRouting.cpp
    src/domain/Track.cpp
    src/domain/PlacedClip.cpp
    src/domain/AudioClip.cpp
    src/domain/AudioMixdownProjectSettings.cpp
    src/io/AudioFileLoader.cpp
    src/io/MonoWavFileWriter.cpp
    src/io/ProjectFile.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/diagnostics/UndoDiagnosticFileLog.cpp
    src/transport/Transport.cpp
    src/ui/UiLayoutSettingsStore.cpp)
target_include_directories(WindowPlacementGroupsFocusedTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(WindowPlacementGroupsFocusedTests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
    JUCE_PLUGINHOST_VST3=0 JUCE_MODAL_LOOPS_PERMITTED=1)
target_link_libraries(WindowPlacementGroupsFocusedTests
    PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_formats
        juce::juce_audio_devices
        juce::juce_audio_processors
        juce::juce_cryptography
        juce::juce_gui_basics
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)

# -----------------------------------------------------------------------------
# SoloFocusedTests: the Solo listening layer + four persistent Solo memories — the production
# Session solo commands (five separate sets, Mute lock in the command path), the pure
# deriveSoloMuteView routing closure (downstream chain + sends, Group feeder closure passing
# stored Mute, MIDI carrier/suppression, Off rules, stale ids), v25 soloMemories persistence
# through the production save/load (incl. pre-v25 and malformed files), the narrow solo-memory
# undo through the REAL UndoRedoCoordinator, and the S-cell / SoloMemoryStrip geometry offscreen.
# No audio device, no window, no VST3 hosting (instrument entry points Session.cpp references are
# satisfied by never-executed link stubs in the test main).
# -----------------------------------------------------------------------------
juce_add_console_app(SoloFocusedTests PRODUCT_NAME "SoloFocusedTests")
target_sources(SoloFocusedTests PRIVATE
    tests/selftest/SoloFocusedTestsMain.cpp
    src/app/UndoRedoCoordinator.cpp
    src/diagnostics/StabilityDiagnosticLog.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/diagnostics/UndoDiagnosticFileLog.cpp
    src/domain/Session.cpp
    src/domain/SessionHistory.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/SessionRouting.cpp
    src/domain/Track.cpp
    src/domain/PlacedClip.cpp
    src/domain/AudioClip.cpp
    src/domain/AudioMixdownProjectSettings.cpp
    src/engine/SoloMuteView.cpp
    src/io/AudioFileLoader.cpp
    src/io/MonoWavFileWriter.cpp
    src/io/ProjectFile.cpp
    src/plugins/PluginInsertHost.cpp
    src/plugins/isolation/IsolatedInsertHosting.cpp
    src/plugins/PluginEditorWindows.cpp
    src/transport/Transport.cpp
    src/ui/TrackHeaderView.cpp
    src/ui/ForbiddenCursor.cpp)
target_include_directories(SoloFocusedTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(SoloFocusedTests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
    JUCE_PLUGINHOST_VST3=1 JUCE_MODAL_LOOPS_PERMITTED=1)
target_link_libraries(SoloFocusedTests
    PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_formats
        juce::juce_audio_devices
        juce::juce_audio_processors
        juce::juce_gui_extra
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)
if (MSVC)
    target_compile_options(SoloFocusedTests PRIVATE /wd4458)
endif()
# UndoRedoCoordinator.h includes the generated JuceHeader.h.
juce_generate_juce_header(SoloFocusedTests)

# -----------------------------------------------------------------------------
# CollapsibleTrackGroupFocusedTests: purely visual collapsible track groups — the production
# TrackLanesView offscreen (header multi-selection, create validation, 4 px collapsed mini-view
# with pixel-sampled grey clip intervals under zoom/scroll, group handle placement + short-click/
# long-press actions, the shared scroll model with anchoring/clamping), Session membership rules
# (Duplicate, delete + snapshot restore, visual dissolve, reorder veto), the narrow group-metadata
# undo through the REAL UndoRedoCoordinator, and v27 persistence (round trip, pre-v27, malformed
# metadata safe fallback). No audio device, no window, no instrument runtime (instrument entry
# points referenced by the linked sources are satisfied by never-executed link stubs).
# -----------------------------------------------------------------------------
juce_add_console_app(CollapsibleTrackGroupFocusedTests PRODUCT_NAME "CollapsibleTrackGroupFocusedTests")
target_sources(CollapsibleTrackGroupFocusedTests PRIVATE
    tests/selftest/CollapsibleTrackGroupFocusedTestsMain.cpp
    src/app/ClipPasteboardController.cpp
    src/app/UndoRedoCoordinator.cpp
    src/audio/LatencySettingsStore.cpp
    src/diagnostics/StabilityDiagnosticLog.cpp
    src/diagnostics/ProjectLoadDiagnosticLog.cpp
    src/diagnostics/UndoDiagnosticFileLog.cpp
    src/domain/Session.cpp
    src/domain/SessionHistory.cpp
    src/domain/SessionSnapshot.cpp
    src/domain/SessionRouting.cpp
    src/domain/Track.cpp
    src/domain/PlacedClip.cpp
    src/domain/AudioClip.cpp
    src/domain/AudioMixdownProjectSettings.cpp
    src/engine/RecorderService.cpp
    src/io/AudioFileLoader.cpp
    src/io/AudioWaveformCache.cpp
    src/io/MonoWavFileWriter.cpp
    src/io/ProjectFile.cpp
    src/plugins/PluginInsertHost.cpp
    src/plugins/isolation/IsolatedInsertHosting.cpp
    src/plugins/PluginEditorWindows.cpp
    src/transport/Transport.cpp
    src/ui/ClipWaveformView.cpp
    src/ui/TimelineViewportModel.cpp
    src/ui/TimelineRulerView.cpp
    src/ui/TimelineLocatorPainter.cpp
    src/ui/TrackHeaderView.cpp
    src/ui/TrackLanesView.cpp
    src/ui/UiPlayheadClock.cpp
    src/ui/ForbiddenCursor.cpp)
target_include_directories(CollapsibleTrackGroupFocusedTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(CollapsibleTrackGroupFocusedTests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
    JUCE_PLUGINHOST_VST3=1 JUCE_MODAL_LOOPS_PERMITTED=1)
target_link_libraries(CollapsibleTrackGroupFocusedTests
    PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_formats
        juce::juce_audio_devices
        juce::juce_audio_processors
        juce::juce_gui_basics
        juce::juce_gui_extra
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)
if (MSVC)
    target_compile_options(CollapsibleTrackGroupFocusedTests PRIVATE /wd4458)
endif()
# UndoRedoCoordinator.h includes the generated JuceHeader.h.
juce_generate_juce_header(CollapsibleTrackGroupFocusedTests)

# JUCE juce_VST3PluginFormat.cpp + VST3 SDK headers: local `iid` triggers MSVC C4458 (hides base member).
# Safe to silence; module sources compile as part of this target.
if (MSVC)
    target_compile_options(MiniDAWLab PRIVATE /wd4458)

    # Stability C1: produce a PDB in Release too so crash minidumps can be symbolized
    # (scripts/package-windows.ps1 archives it under dist\symbols). /OPT:REF and /OPT:ICF
    # keep the Release linker optimizations that /DEBUG would otherwise disable.
    target_compile_options(MiniDAWLab PRIVATE $<$<CONFIG:Release>:/Zi>)
    target_link_options(MiniDAWLab PRIVATE $<$<CONFIG:Release>:/DEBUG /OPT:REF /OPT:ICF>)
endif()

if (WIN32)
    # Stability C1: MiniDumpWriteDump in src/diagnostics/CrashDumpHandler.cpp.
    target_link_libraries(MiniDAWLab PRIVATE dbghelp)
endif()

# -----------------------------------------------------------------------------
# Optional MP3 encoder (packaging / dev convenience): copy locally supplied LAME beside MiniDAWLab.exe.
# Runtime lookup is unchanged: <executable_dir>/Tools/lame/lame.exe (see Tools/lame/README.txt).
# Source (not in git): external_tools/lame/lame.exe
# -----------------------------------------------------------------------------
set(MINIDAW_LAME_LOCAL_EXE "${CMAKE_CURRENT_SOURCE_DIR}/external_tools/lame/lame.exe")
if (EXISTS "${MINIDAW_LAME_LOCAL_EXE}")
    message(STATUS "Optional LAME encoder found at external_tools/lame/lame.exe (post-build will copy beside MiniDAWLab.exe)")
else()
    message(STATUS "Optional LAME encoder not found at external_tools/lame/lame.exe; MP3 export will be disabled unless lame.exe is copied manually.")
endif()

add_custom_command(
    TARGET MiniDAWLab
    POST_BUILD
    COMMAND "${CMAKE_COMMAND}"
            -DLAME_SRC="${MINIDAW_LAME_LOCAL_EXE}"
            "-DLAME_DST=$<TARGET_FILE_DIR:MiniDAWLab>/Tools/lame/lame.exe"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CopyOptionalLame.cmake"
    COMMENT "Optional: copy local LAME encoder for MP3 export (if external_tools/lame/lame.exe exists)"
    VERBATIM)

# -----------------------------------------------------------------------------
# IsolatedInsertFocusedTests: the shared isolated-insert helper (AmpliTube 4). Starts the built
# MiniDAWLab.exe as helper; deterministic checks with DAL Mono Delay, real AmpliTube 4 when
# installed. Needs the MiniDAWLab target built first.
# -----------------------------------------------------------------------------
juce_add_console_app(IsolatedInsertFocusedTests PRODUCT_NAME "IsolatedInsertFocusedTests")
target_sources(IsolatedInsertFocusedTests PRIVATE
    tests/selftest/IsolatedInsertFocusedTestsMain.cpp
    src/plugins/isolation/IsolatedInsertHosting.cpp)
target_include_directories(IsolatedInsertFocusedTests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(IsolatedInsertFocusedTests PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0
    JUCE_PLUGINHOST_VST3=1 JUCE_MODAL_LOOPS_PERMITTED=1)
target_link_libraries(IsolatedInsertFocusedTests
    PRIVATE
        juce::juce_audio_basics
        juce::juce_audio_processors
        juce::juce_gui_extra
        juce::juce_events
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags
)

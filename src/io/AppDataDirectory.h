#pragma once

// =============================================================================
// AppDataDirectory — the one folder for DAL's machine-local settings, caches and logs
// =============================================================================
//
// Normally `%APPDATA%\MiniDAWLab\` (audio-device.xml, ui-layout.xml, plugin catalogs, logs,
// autosave pointer). For isolated test runs the environment variable MINIDAWLAB_SETTINGS_DIR, when
// it holds an absolute path, replaces that folder for this process and for child processes that
// inherit the environment (plugin scan, plugin host helpers). Nothing else changes; users never
// set it.
// =============================================================================

#include <juce_core/juce_core.h>

[[nodiscard]] inline juce::File miniDawAppDataDirectory()
{
    const juce::String overrideDir = juce::SystemStats::getEnvironmentVariable("MINIDAWLAB_SETTINGS_DIR", {}).trim();
    if (overrideDir.isNotEmpty() && juce::File::isAbsolutePath(overrideDir))
    {
        return juce::File(overrideDir);
    }
    return juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory).getChildFile("MiniDAWLab");
}

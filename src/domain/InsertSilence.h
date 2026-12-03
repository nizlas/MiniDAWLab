#pragma once

// =============================================================================
// InsertSilence — "Insert silence": N whole bars inserted before a bar, across the project (pure)
// =============================================================================
//
// ROLE IN THE ARCHITECTURE
//   The one definition of WHERE the insertion happens and HOW LONG it is, plus the time mapping
//   every owner of time-bound data applies (`SessionSnapshot::withInsertSilence` for audio events,
//   locators and the arrangement extent; `InstrumentTrackController::applyInsertSilence` for MIDI
//   events). The command (`app/InsertSilenceCommand`) builds one plan, validates it, and runs every
//   owner inside ONE undo step. Nothing here touches sessions, threads or UI.
//
// MUSICAL TIME
//   DAL has one global tempo and one global time signature (`ProjectMusicalTime`; there is no
//   tempo / meter map). Bars are counted from sample 0 = bar 1 with the same beat formula as the
//   arrangement snap (`beatToSample`, quarter-note beats, `beatsPerBar` = numerator * 4 /
//   denominator), so the insertion lands exactly on a bar line and every shifted bar line lands on
//   a later bar line: old bar B starts where new bar B + N starts. Snap settings play no part.
//
// THE MAPPING (P = insert position, L = inserted length, both samples)
//   * a position before P stays; a position at or after P moves to position + L;
//   * an interval ending at or before P stays; one starting at or after P moves by L; one that
//     crosses P (start < P < end) is split there by the owners of events (left part stays, right
//     part moves by L) and stretched by owners of plain intervals (locator range).
//   The inserted range [P, P + L) receives no event content.
// =============================================================================

#include "domain/MusicalTimeConversions.h"
#include "domain/ProjectMusicalTime.h"

#include <cmath>
#include <cstdint>
#include <optional>

namespace insert_silence
{
    /// Largest bar number and bar count the dialog accepts (keeps every sample position far from
    /// int64 overflow at any supported rate and tempo).
    inline constexpr int kMaxBarNumber = 100000;
    inline constexpr int kMaxBarCount = 10000;
    /// No position after the insertion may exceed this (about 6 years at 192 kHz).
    inline constexpr std::int64_t kMaxTimelineSample = (std::int64_t)1 << 45;

    /// Sample where bar `bar` (1-based) starts. Bar 1 starts at 0.
    [[nodiscard]] inline std::int64_t barStartSample(const int bar, const ProjectMusicalTime mt, const double sampleRate) noexcept
    {
        if (bar <= 1)
        {
            return 0;
        }
        return beatToSample(static_cast<double>(bar - 1) * beatsPerBar(mt), mt, sampleRate);
    }

    /// The bar a sample position lies INSIDE (1-based): bar B for barStart(B) <= s < barStart(B + 1).
    /// A position exactly on a bar line belongs to the bar that starts there. Negative: bar 1.
    [[nodiscard]] inline int barContainingSample(const std::int64_t sample, const ProjectMusicalTime mt, const double sampleRate) noexcept
    {
        if (sample <= 0)
        {
            return 1;
        }
        const double perBar = beatsPerBar(mt);
        const double beats = sampleToBeatPosition(sample, mt, sampleRate);
        if (perBar <= 0.0 || !std::isfinite(beats))
        {
            return 1;
        }
        double estimate = std::floor(beats / perBar) + 1.0;
        estimate = std::fmin(std::fmax(estimate, 1.0), (double)kMaxBarNumber + 1.0);
        int bar = (int)estimate;
        // The floating estimate can be one off at a bar line; settle it with the exact starts.
        while (bar > 1 && barStartSample(bar, mt, sampleRate) > sample)
        {
            --bar;
        }
        while (bar <= kMaxBarNumber && barStartSample(bar + 1, mt, sampleRate) <= sample)
        {
            ++bar;
        }
        return bar;
    }

    struct Plan
    {
        int beforeBar = 1;
        int barCount = 1;
        /// Insert position P (start of `beforeBar`).
        std::int64_t positionSamples = 0;
        /// Inserted length L (= start of bar `beforeBar + barCount` minus P).
        std::int64_t lengthSamples = 0;
    };

    enum class PlanError
    {
        none,
        barOutOfRange,
        countOutOfRange,
        noSampleRate,
        emptyLength,
    };

    /// Build the plan for "insert `barCount` bars before bar `beforeBar`". `error` says why not.
    [[nodiscard]] inline std::optional<Plan> makePlan(const int beforeBar,
                                                      const int barCount,
                                                      const ProjectMusicalTime mt,
                                                      const double sampleRate,
                                                      PlanError* error = nullptr) noexcept
    {
        const auto fail = [error](const PlanError e) -> std::optional<Plan> {
            if (error != nullptr)
            {
                *error = e;
            }
            return std::nullopt;
        };
        if (beforeBar < 1 || beforeBar > kMaxBarNumber)
        {
            return fail(PlanError::barOutOfRange);
        }
        if (barCount < 1 || barCount > kMaxBarCount)
        {
            return fail(PlanError::countOutOfRange);
        }
        if (!(sampleRate > 0.0) || !std::isfinite(sampleRate))
        {
            return fail(PlanError::noSampleRate);
        }
        Plan p;
        p.beforeBar = beforeBar;
        p.barCount = barCount;
        p.positionSamples = barStartSample(beforeBar, mt, sampleRate);
        p.lengthSamples = barStartSample(beforeBar + barCount, mt, sampleRate) - p.positionSamples;
        if (p.lengthSamples <= 0 || p.positionSamples < 0)
        {
            return fail(PlanError::emptyLength);
        }
        if (error != nullptr)
        {
            *error = PlanError::none;
        }
        return p;
    }

    /// A position after the insertion: before P stays, at or after P moves by L.
    [[nodiscard]] inline std::int64_t mapPosition(const std::int64_t sample, const Plan& p) noexcept
    {
        return sample >= p.positionSamples ? sample + p.lengthSamples : sample;
    }

    /// True when a position after the insertion would exceed `kMaxTimelineSample`.
    [[nodiscard]] inline bool overflowsAfterInsert(const std::int64_t latestEndSample, const Plan& p) noexcept
    {
        return latestEndSample > kMaxTimelineSample - p.lengthSamples;
    }
} // namespace insert_silence

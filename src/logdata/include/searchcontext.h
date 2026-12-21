/*
 * Copyright (C) 2026 Anton Filimonov and other contributors
 *
 * This file is part of klogg.
 *
 * klogg is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * klogg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with klogg.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef KLOGG_SEARCHCONTEXT_H
#define KLOGG_SEARCHCONTEXT_H

#include <algorithm>
#include <cstdint>

namespace klogg::search {

// Canonical grep -B / -A / -C context mode shared by single-file and folder
// search controls, models, and scanners.
enum class ContextLinesMode : std::uint8_t {
    None = 0,
    Before = 1,
    After = 2,
    Around = 3,
};

// Shared context-window configuration (before = -B, after = -A).
struct ContextOptions {
    int before = 0;
    int after = 0;

    constexpr bool isEmpty() const { return before <= 0 && after <= 0; }

    constexpr ContextOptions clamped() const
    {
        return { before > 0 ? before : 0, after > 0 ? after : 0 };
    }

    constexpr bool operator==( const ContextOptions& other ) const
    {
        return before == other.before && after == other.after;
    }

    constexpr bool operator!=( const ContextOptions& other ) const { return !( *this == other ); }
};

constexpr ContextOptions resolveContextOptions( int mode, int count )
{
    const int clampedCount = count > 0 ? count : 0;
    switch ( mode ) {
        case static_cast<int>( ContextLinesMode::Before ):
            return { clampedCount, 0 };
        case static_cast<int>( ContextLinesMode::After ):
            return { 0, clampedCount };
        case static_cast<int>( ContextLinesMode::Around ):
            return { clampedCount, clampedCount };
        default:
            return { 0, 0 };
    }
}

constexpr ContextOptions resolveContextOptions( ContextLinesMode mode, int count )
{
    return resolveContextOptions( static_cast<int>( mode ), count );
}

// Expands ascending 0-based seed line numbers into merged, clamped half-open
// intervals [rangeStart, rangeEnd) within [0, totalLines). Shared by single-file
// LogFilteredData::buildContextLines and scanSingleFile's block-scan path so
// clamping and overlap merging cannot diverge between modes.
template <typename SeedRange, typename OnRange>
void expandContextRanges( const SeedRange& sortedSeeds, ContextOptions options, uint64_t totalLines,
                          OnRange&& onRange )
{
    const auto clamped = options.clamped();
    if ( totalLines == 0 ) {
        return;
    }

    const auto beforeCount = static_cast<uint64_t>( clamped.before );
    const auto afterCount = static_cast<uint64_t>( clamped.after );
    uint64_t pendingStart = 0;
    uint64_t pendingEnd = 0;
    bool hasPending = false;

    for ( const uint64_t seedLine : sortedSeeds ) {
        if ( seedLine >= totalLines ) {
            continue;
        }
        const uint64_t rangeStart = seedLine >= beforeCount ? seedLine - beforeCount : 0;
        const uint64_t remaining = totalLines - 1 - seedLine;
        const uint64_t rangeEnd = seedLine + 1 + std::min( afterCount, remaining );
        if ( !hasPending ) {
            pendingStart = rangeStart;
            pendingEnd = rangeEnd;
            hasPending = true;
        }
        else if ( rangeStart <= pendingEnd ) {
            pendingEnd = std::max( pendingEnd, rangeEnd );
        }
        else {
            onRange( pendingStart, pendingEnd );
            pendingStart = rangeStart;
            pendingEnd = rangeEnd;
        }
    }
    if ( hasPending ) {
        onRange( pendingStart, pendingEnd );
    }
}

} // namespace klogg::search

#endif // KLOGG_SEARCHCONTEXT_H

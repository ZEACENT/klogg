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

#ifndef KLOGG_LINEINTERPRETATIONPOLICY_H
#define KLOGG_LINEINTERPRETATIONPOLICY_H

#include <QRegularExpression>
#include <QString>

#include <cstdint>
#include <string_view>
#include <utility>

#include "ansicolorprocessor.h"

namespace klogg {

// Shared per-record text interpretation contract consumed by single-file
// indexing/search, snapshots, retained folder sources, and folder search.
// Extending this struct automatically propagates future single-file line
// interpretation rules to folder mode without duplicating call-site plumbing.
struct LineInterpretationPolicy {
    enum class TrailingCrPolicy : std::uint8_t { StripFramingCr, Preserve };

    AnsiProcessingMode ansiMode = AnsiProcessingMode::Plain;
    QRegularExpression prefilterPattern;
    TrailingCrPolicy trailingCrPolicy = TrailingCrPolicy::StripFramingCr;

    bool isPlainPassThrough( std::string_view rawUtf8Bytes ) const
    {
        const bool ansiNoop = ansiMode == AnsiProcessingMode::Plain
                              || rawUtf8Bytes.find( '\x1b' ) == std::string_view::npos;
        return ansiNoop && prefilterPattern.pattern().isEmpty();
    }

    ProcessedAnsiLine processLine( QString line ) const
    {
        return processLogLine( std::move( line ), ansiMode, prefilterPattern );
    }

    bool operator==( const LineInterpretationPolicy& other ) const
    {
        return ansiMode == other.ansiMode && prefilterPattern == other.prefilterPattern
               && trailingCrPolicy == other.trailingCrPolicy;
    }

    bool operator!=( const LineInterpretationPolicy& other ) const
    {
        return !( *this == other );
    }
};

} // namespace klogg

#endif // KLOGG_LINEINTERPRETATIONPOLICY_H

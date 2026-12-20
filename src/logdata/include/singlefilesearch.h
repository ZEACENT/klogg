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

#ifndef KLOGG_SINGLEFILESEARCH_H
#define KLOGG_SINGLEFILESEARCH_H

#include <QRegularExpression>
#include <QTextDecoder>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

#include "ansicolorprocessor.h"
#include "encodingdetector.h"
#include "linetypes.h"
#include "regularexpression.h"
#include "searchablelogdata.h"

namespace klogg::search {

inline bool canBorrowNormalizedUtf8( std::string_view bytes, const EncodingParameters& params,
                                     AnsiProcessingMode ansiMode,
                                     const QRegularExpression& prefilter = {} )
{
    const bool ansiNoop = ansiMode == AnsiProcessingMode::Plain
                          || bytes.find( '\x1b' ) == std::string_view::npos;
    return ansiNoop && prefilter.pattern().isEmpty()
           && SearchableLogData::RawLines::canBorrowNormalizedUtf8( bytes, params );
}

template <typename OnMatch>
void matchUtf8Block( const PatternMatcher& matcher, std::string_view buffer,
                     const klogg::vector<qint64>& endOfLines,
                     const klogg::vector<std::string_view>* lines, bool useBlockScan,
                     OnMatch&& onMatch )
{
    const auto lineViewAt = [ & ]( size_t index ) -> std::string_view {
        if ( lines != nullptr ) {
            return ( *lines )[ index ];
        }
        const qint64 lineEnd = endOfLines[ index ];
        const qint64 lineStart = ( index == 0u ) ? 0 : endOfLines[ index - 1u ];
        const qint64 contentLen
            = ( lineEnd > lineStart && buffer[ static_cast<size_t>( lineEnd - 1 ) ] == '\n' )
                  ? ( lineEnd - 1 - lineStart )
                  : ( lineEnd - lineStart );
        return buffer.substr( static_cast<size_t>( lineStart ),
                              static_cast<size_t>( std::max<qint64>( contentLen, 0 ) ) );
    };

    const bool blockScanEligible = useBlockScan && matcher.hasBufferScan() && !buffer.empty()
                                   && !endOfLines.empty()
                                   && buffer.size() <= std::numeric_limits<unsigned int>::max();
    if ( blockScanEligible ) {
        klogg::vector<uint64_t> matched;
        matcher.scanBuffer( buffer.data(), static_cast<unsigned int>( buffer.size() ), endOfLines,
                            matched );
        for ( const uint64_t matchedIdx : matched ) {
            if ( matchedIdx < endOfLines.size() ) {
                const auto index = static_cast<size_t>( matchedIdx );
                onMatch( matchedIdx, getUntabifiedLength( lineViewAt( index ) ) );
            }
        }
        return;
    }

    for ( size_t index = 0; index < endOfLines.size(); ++index ) {
        const auto lineView = lineViewAt( index );
        if ( matcher.hasMatch( lineView ) ) {
            onMatch( static_cast<uint64_t>( index ), getUntabifiedLength( lineView ) );
        }
    }
}

template <typename OnMatch>
void matchRawLines( const PatternMatcher& matcher, const SearchableLogData::RawLines& rawLines,
                    bool useBlockScan, OnMatch&& onMatch )
{
    const auto block = rawLines.buildUtf8Block();
    matchUtf8Block( matcher, block.buffer, block.endOfLines, &block.lines, useBlockScan,
                    std::forward<OnMatch>( onMatch ) );
}

inline std::string_view normalizeRecordToUtf8( std::string_view rawRecord, LineNumber lineNumber,
                                               const EncodingParameters& params,
                                               AnsiProcessingMode ansiMode,
                                               std::optional<SearchableLogData::RawLines>& storage )
{
    if ( canBorrowNormalizedUtf8( rawRecord, params, ansiMode ) ) {
        return rawRecord;
    }
    auto& raw = storage.emplace();
    raw.startLine = lineNumber;
    raw.buffer.assign( rawRecord.begin(), rawRecord.end() );
    // Callers exclude the physical separator; the synthetic boundary satisfies
    // shared strict decoding for complete and EOF records.
    raw.endOfLines.push_back( static_cast<qint64>( rawRecord.size() ) + params.lineFeedWidth );
    raw.textDecoder = { std::make_unique<QTextDecoder>( params.codec ), params };
    raw.ansiProcessingMode = ansiMode;
    const auto block = raw.buildUtf8Block();
    return block.lines.front();
}

} // namespace klogg::search

#endif // KLOGG_SINGLEFILESEARCH_H
